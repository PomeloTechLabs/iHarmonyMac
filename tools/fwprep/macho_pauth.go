// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"debug/macho"
	"fmt"
	"os"
)

func machoCmd(args []string, rewrite bool) error {
	if len(args) != 2 {
		return fmt.Errorf("Mach-O extraction requires an input and a new output file")
	}
	data, err := os.ReadFile(args[0])
	if err != nil {
		return err
	}
	if fat, err := macho.NewFatFile(bytes.NewReader(data)); err == nil {
		var arm64 *macho.FatArch
		for i := range fat.Arches {
			slice := &fat.Arches[i]
			if slice.Cpu != macho.CpuArm64 {
				continue
			}
			if arm64 == nil || slice.SubCpu&0x00ffffff == 2 {
				arm64 = slice
			}
		}
		if arm64 == nil {
			return fmt.Errorf("universal Mach-O has no ARM64 slice")
		}
		start, length := uint64(arm64.Offset), uint64(arm64.Size)
		if start > uint64(len(data)) || length > uint64(len(data))-start {
			return fmt.Errorf("ARM64 slice extends past Mach-O")
		}
		data = data[start : start+length]
	} else if err != macho.ErrNotFat {
		return err
	}
	image, err := macho.NewFile(bytes.NewReader(data))
	if err != nil {
		return err
	}
	defer image.Close()
	if image.Cpu != macho.CpuArm64 {
		return fmt.Errorf("input slice must be an ARM64 Mach-O")
	}
	for _, cmd := range image.Loads {
		raw := cmd.Raw()
		if len(raw) >= 20 && le.Uint32(raw) == 0x2c && le.Uint32(raw[16:]) != 0 {
			return fmt.Errorf("macho-pauth cannot prepare encrypted code")
		}
	}
	count := 0
	if rewrite {
		for _, section := range image.Sections {
			if section.Flags&(sectInstrPure|sectInstrSome) == 0 {
				continue
			}
			start := uint64(section.Offset)
			if start > uint64(len(data)) || section.Size > uint64(len(data))-start || start%4 != 0 {
				return fmt.Errorf("invalid Mach-O instruction section %s", section.Name)
			}
			for off := start; off+4 <= start+section.Size; off += 4 {
				if word := rewrittenPauth(le.Uint32(data[off:])); word != 0 {
					le.PutUint32(data[off:], word)
					count++
				}
			}
		}
	}
	out, err := os.OpenFile(args[1], os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0700)
	if err != nil {
		return err
	}
	_, writeErr := out.Write(data)
	closeErr := out.Close()
	if writeErr != nil {
		os.Remove(args[1])
		return writeErr
	}
	if closeErr != nil {
		os.Remove(args[1])
		return closeErr
	}
	if rewrite {
		fmt.Printf("rewrote %d PAC instructions in %s\n", count, args[0])
	} else {
		fmt.Printf("extracted original ARM64 slice from %s\n", args[0])
	}
	return nil
}
