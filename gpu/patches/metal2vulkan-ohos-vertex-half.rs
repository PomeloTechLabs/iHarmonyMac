// SPDX-License-Identifier: GPL-3.0-or-later
//! Keep the compositor's packed colours in two u32 lanes. The affected
//! compiler faults on the native half4 vertex path. Match the whole pattern
//! before rewriting, including all uses of half and the intermediate values.
use rspirv::binary::Assemble;
use rspirv::dr::{self, Instruction, Operand as O};
use rspirv::spirv::{Capability, Decoration, ExecutionMode, ExecutionModel, GlslStd450Op, Op};
use std::collections::HashMap;

fn has_float16_capability(words: &[u32]) -> bool {
    // SPIR-V §2.4 places every OpCapability immediately after the 5-word header.
    let mut at = 5;
    while let Some(&instruction) = words.get(at) {
        let width = (instruction >> 16) as usize;
        if width == 0 || width > words.len() - at {
            return false;
        }
        if instruction as u16 != Op::Capability as u16 {
            return false;
        }
        if width == 2 && words[at + 1] == Capability::Float16 as u32 {
            return true;
        }
        at += width;
    }
    false
}

pub(crate) fn lower(words: &[u32]) -> Option<Vec<u32>> {
    if !has_float16_capability(words) {
        return None;
    }
    let mut module = dr::load_words(words).ok()?;
    let [entry] = module.entry_points.as_slice() else { return None };
    if !matches!(entry.operands.first(), Some(O::ExecutionModel(ExecutionModel::Vertex)))
        || module.functions.len() != 1
    {
        return None;
    }
    let glsl = module.ext_inst_imports.iter().find(|i|
        matches!(i.operands.as_slice(), [O::LiteralString(name)] if name == "GLSL.std.450")
    )?.result_id?;
    let ty = |op, args: &[O]| module.types_global_values.iter()
        .find(|i| i.class.opcode == op && i.operands == args)?.result_id;
    let uint = ty(Op::TypeInt, &[O::LiteralBit32(32), O::LiteralBit32(0)])?;
    let float = ty(Op::TypeFloat, &[O::LiteralBit32(32)])?;
    let half = ty(Op::TypeFloat, &[O::LiteralBit32(16)])?;
    let vector = |base, n| ty(Op::TypeVector, &[O::IdRef(base), O::LiteralBit32(n)]);
    let (u2, f2, f4, h4) = (vector(uint, 2)?, vector(float, 2)?, vector(float, 4)?, vector(half, 4)?);
    let types: HashMap<_, _> = module.all_inst_iter()
        .filter_map(|i| i.result_id.zip(i.result_type)).collect();
    let mut next = module.header.as_ref()?.bound;
    let mut removed = vec![half, h4];
    let mut counts = (0, 0);
    let mut rounded = None;
    for block in &mut module.functions[0].blocks {
        let mut source = std::mem::take(&mut block.instructions).into_iter();
        let dst = &mut block.instructions;
        while let Some(first) = source.next() {
            if first.result_type != Some(h4) {
                dst.push(first);
                continue;
            }
            let last = source.next()?;
            let tmp = first.result_id?;
            let [O::IdRef(value)] = first.operands.as_slice() else { return None };
            if last.class.opcode != Op::FConvert || last.result_type != Some(f4)
                || last.operands != [O::IdRef(tmp)] { return None; }
            let result = last.result_id?;
            let packed = match (first.class.opcode, *types.get(value)?) {
                (Op::Bitcast, t) if t == u2 => { counts.0 += 1; true }
                (Op::FConvert, t) if t == f4 => {
                    counts.1 += 1;
                    rounded = Some(result);
                    false
                }
                _ => return None,
            };
            removed.push(tmp);
            let mut emit = |op, ty, args| {
                let id = next;
                next = next.checked_add(1)?;
                dst.push(Instruction::new(op, Some(ty), Some(id), args));
                Some(O::IdRef(id))
            };
            // Each low word supplies x,y, each high word z,w. For the
            // float4 -> half4 -> float4 round trip keep the quantisation.
            let mut parts = Vec::new();
            for lane in 0..2 {
                let word = if packed {
                    emit(Op::CompositeExtract, uint, vec![O::IdRef(*value), O::LiteralBit32(lane)])?
                } else {
                    let pair = emit(Op::VectorShuffle, f2, vec![O::IdRef(*value), O::IdRef(*value),
                        O::LiteralBit32(lane*2), O::LiteralBit32(lane*2+1)])?;
                    emit(Op::ExtInst, uint, vec![O::IdRef(glsl),
                        O::LiteralExtInstInteger(GlslStd450Op::PackHalf2x16 as u32), pair])?
                };
                parts.push(emit(Op::ExtInst, f2, vec![O::IdRef(glsl),
                    O::LiteralExtInstInteger(GlslStd450Op::UnpackHalf2x16 as u32), word])?);
            }
            dst.push(Instruction::new(Op::CompositeConstruct, Some(f4), Some(result), parts));
        }
    }
    if counts != (2, 1) { return None; }
    module.header.as_mut()?.bound = next;
    module.types_global_values.retain(|i| i.result_id != Some(half) && i.result_id != Some(h4));
    module.annotations.retain(|i| !(i.class.opcode == Op::Decorate && matches!(
        i.operands.as_slice(), [O::IdRef(id), O::Decoration(Decoration::NoContraction)]
            if removed.contains(id) || Some(*id) == rounded
    )));
    if module.execution_modes.iter().any(|i| !matches!(i.operands.as_slice(),
        [O::IdRef(_), O::ExecutionMode(ExecutionMode::SignedZeroInfNanPreserve |
            ExecutionMode::RoundingModeRTE), O::LiteralBit32(16)])) {
        return None;
    }
    module.execution_modes.clear();
    module.capabilities.retain(|i| !matches!(i.operands.as_slice(),
        [O::Capability(Capability::Float16 | Capability::SignedZeroInfNanPreserve |
            Capability::RoundingModeRTE)]));
    if module.all_inst_iter().any(|i| i.result_type.is_some_and(|t| removed.contains(&t))
        || i.operands.iter().any(|o| matches!(o, O::IdRef(id) if removed.contains(id)))) {
        return None;
    }
    Some(module.assemble())
}
