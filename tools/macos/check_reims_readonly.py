"""Run host regressions against the applied OHOS overlays in build/gpu-src.

Extract actual Rust accounting, baseline and merge code. Only external device,
logging, and pipeline interfaces are stand-ins. This does not execute Vulkan.
"""
import os
from pathlib import Path
import subprocess
import tempfile


root = Path("build/gpu-src")
r = root / "reims-vgpu/crates/reims-vgpu-vulkan/src/rt_platform"
m = root / "metal2vulkan/crates/metal2vulkan-runtime/src"
c = (r / "copied.rs").read_text()
cmd = (m / "command.rs").read_text()
render = (m / "render_encoder.rs").read_text()
rc = (r / "command.rs").read_text()
assert (rc.index("self.kept.copies().escaped(") < rc.index("register_writers(&copies,")
        < rc.index("self.part_sync.filter(") < rc.index("super::copied::copy_in(&copies_in)"))
assert rc.count("let merges = super::copied::writes(&copies_merge);") == 1
assert (r / "render.rs").read_text().count("used.render_buffer(") == 3
assert "building.ohos_note_draw(false);" in (m / "encoder.rs").read_text()
assert (r / "texture.rs").read_text().count("copy.require_merge();") == 1
assert (r / "buffer.rs").read_text().count("copy.require_merge();") == 2
assert (r / "device.rs").read_text().count("copy.require_merge();") == 2
assert c.index("Kind::Merges if reset") < c.index("Kind::Merges => u.copied.merge_back_use(")


def span(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


def item(source, name):
    first = source.index(name)
    depth = 0
    for k in range(source.index("{", first), len(source)):
        if source[k] == "{":
            depth += 1
        elif source[k] == "}":
            depth -= 1
            if depth == 0:
                return source[first:k + 1]
    raise ValueError(name)


common = """
#![allow(dead_code)]
mod copied {
use std::{sync::{Arc,atomic::{AtomicBool,AtomicUsize,Ordering}},ops::Range,ptr::NonNull};
const CHUNK:usize=4096;
const WORDS:usize=CHUNK / 8;
type NoCopyDeallocator=fn();
mod log {
    macro_rules! info { ($($arg:tt)*) => {{}} }
    pub(crate) use info;
}
#[derive(Default)]
struct Mutex<T>(std::sync::Mutex<T>);
impl<T> Mutex<T> {
    fn new(value:T)->Self {Self(std::sync::Mutex::new(value))}
    fn lock(&self)->std::sync::MutexGuard<'_, T> {self.0.lock().unwrap()}
}
pub(super) struct RtBuffer(Arc<Copied>);
impl RtBuffer {fn copied(&self)->Option<&Arc<Copied>> {Some(&self.0)}}
trait AsU64 {fn to_u64(self)->u64;}
impl AsU64 for usize {fn to_u64(self)->u64 {self as u64}}
trait AsSize {fn to_usize(self)->usize;}
impl AsSize for u64 {fn to_usize(self)->usize {self as usize}}
mod rt {
    pub struct Block;
    #[derive(Default)]
    pub struct Building {pub readonly_draws: Option<bool>}
    impl Building { NOTE }
    pub struct CommandBuffer(pub Option<Building>);
    impl CommandBuffer {
        fn building<F:FnOnce(&Building)->Result<bool,()>>(&self,f:F)->Result<bool,()> {
            f(self.0.as_ref().ok_or(())?)
        }
        GATE
    }
}
enum Call {Direct{},Indexed{},Indirect,Commands}
struct Access(bool);
impl Access {fn writes(&self)->bool {self.0}}
struct Draws {writes_memory:bool,writes_unbound:bool,buffers:Vec<(usize,u32,Access)>}
struct Compiled {draws:Draws}
struct Inner {compiled:Compiled}
struct State {inner:Inner}
struct Facts {host:bool}
struct Encoder {facts:Facts,pipeline:Option<State>}
impl Encoder {
    fn record(&self,building:&mut rt::Building,commands:bool,patches:bool,call:Call) {
        RECORD
    }
}
"""
common = common.replace("NOTE", item(cmd, "pub(crate) fn ohos_note_draw"))
common = common.replace("GATE", item(cmd, "pub fn ohos_readonly_draws"))
common = common.replace("RECORD", span(render, "building.ohos_note_draw(", "        if unslotted {"))

body = [
    "#[derive(Clone,Copy,Debug,PartialEq,Eq)]", item(c, "pub(super) enum Kind {"),
    "#[derive(Clone)]", span(c, "pub(super) struct CopyUse {", "impl Ranges {"),
    item(c, "impl Ranges {"),
    "#[derive(Clone,Default)] pub struct Used(Arc<Mutex<Vec<CopyUse>>>); impl Used {",
    *[item(c, name) for name in ("pub(super) fn add(", "fn note(&self, copied:",
                                 "fn add_ranges(", "pub(super) fn render_buffer(",
                                 "pub(super) fn take(")], "}",
    item(c, "pub(super) fn register_writers("), item(c, "fn merge_ranges("),
    span(c, "#[derive(Default)]\npub(super) struct PartSync(", "/// Tracks writing commits"),
    span(c, "const SPARE_PAGE_CAP:", "impl Drop for Copied {"),
    span(c, "impl Copied {", "#[cfg(test)]\nmod tests {"),
    span(c, "    fn chunks(n: usize)", "    #[test]"),
]
existing = [
    "a_copy_syncs_the_bytes_each_side_changed",
    "a_store_writes_only_the_bytes_to_be_written",
    "sparse_baseline_keeps_uniform_pages_unallocated_and_demotes_clean_zeros",
    "sparse_baseline_reuses_spare_pages_across_uniform_and_gradient_alternation",
    "sparse_baseline_handles_oom_fault_injection_and_recovers",
]
body.extend(item(c, "fn " + name + "(") for name in existing)

tests = """
fn command(decision:Option<bool>)->rt::CommandBuffer {
    rt::CommandBuffer(Some(rt::Building{readonly_draws:decision}))
}
fn fixture(kind:Kind)->(Box<[u64]>, Box<[u64]>, Arc<Copied>) {
    let mut home=chunks(2);
    let mut gpu=chunks(2);
    let ptr=NonNull::new(home.as_mut_ptr().cast::<u8>()).unwrap();
    let copy=NonNull::new(gpu.as_mut_ptr().cast::<u8>()).unwrap();
    // Both allocations live until after all of this case's CopyUse handles.
    let cop=unsafe {Copied::new(ptr,CHUNK*2,kind,(copy,CHUNK*2,None))}.unwrap();
    (home,gpu,Arc::new(cop))
}
fn reader(copy:&Arc<Copied>)->Vec<CopyUse> {
    let used=Used::default();
    used.render_buffer(&RtBuffer(copy.clone()));
    let raw=used.take();
    register_writers(&raw,&command(Some(true)));
    raw
}
fn scan(u:&CopyUse)->(u64,u64) {
    u.copied.merge_back_use(u.writes.chunks(&Ranges::EMPTY,u.copied.len),Some(u))
}
pub fn run() {
    let enabled=std::env::var_os("MINE_PANEL_READONLY").as_deref()!=Some(std::ffi::OsStr::new("0"));
    let split=std::env::var_os("MINE_PANEL_PART_SYNC").unwrap()=="1";
    let mut checks=0;
    for mask in 0u32..512 {
        let d=Draws{writes_memory:mask&1!=0,writes_unbound:mask&2!=0,buffers:vec![(0,0,Access(mask&4!=0))]};
        let pipeline=(mask&8==0).then_some(State{inner:Inner{compiled:Compiled{draws:d}}});
        let e=Encoder{pipeline, facts:Facts{host:mask&16!=0}};
        let mut b=rt::Building::default();
        assert!(!rt::CommandBuffer(None).ohos_readonly_draws());
        assert_eq!(b.readonly_draws,None);
        b.ohos_note_draw(true);
        let call=if mask&128!=0 {Call::Indirect} else if mask&256!=0 {Call::Indexed{}} else {Call::Direct{}};
        e.record(&mut b,mask&32!=0,mask&64!=0,call);
        b.ohos_note_draw(true);
        assert_eq!(rt::CommandBuffer(Some(b)).ohos_readonly_draws(),mask&255==0);
        checks+=1;
    }
    for kind in [Kind::Merges,Kind::Drops,Kind::Unchanging{copy_on_write:false}] {
        for mask in 0u32..1024 {
            for decision in [None,Some(false),Some(true)] {
                let (_home,_gpu,cop)=fixture(kind);
                let used=Used::default();
                let buf=RtBuffer(cop.clone());
                let mut only=true;
                for i in 0..5 {
                    match (mask>>(2*i))&3 {
                        0=>used.render_buffer(&buf),
                        1=>used.add(Some(&cop),false),
                        2=>{used.add(Some(&cop),true);only=false},
                        _=>{used.add_ranges(&cop,true,0,[7..13]);only=false}
                    }
                }
                used.render_buffer(&buf);
                let raw=used.take();
                register_writers(&raw,&command(decision));
                let skip=enabled && only && decision==Some(true);
                assert_eq!(raw.len(),1);
                assert_eq!(raw[0].writes,Ranges::All);
                assert_eq!(raw[0].reads,Ranges::All);
                assert_eq!(cop.force_merge.load(Ordering::SeqCst),kind==Kind::Merges && !skip);
                let sync=PartSync::default();
                let (_,def,hold)=sync.filter(raw.clone(), true);
                let (upload,back,_)=sync.filter(raw,false);
                if split && kind==Kind::Merges {
                    assert!(def.is_empty() && hold.len()==1);
                    assert!(upload.is_empty());
                } else {
                    assert_eq!(def.len(),1);
                    assert_eq!(upload.len(),1);
                }
                assert_eq!(back.len(),1);
                assert_eq!(back[0].writes,Ranges::All);
                if kind==Kind::Merges {
                    assert_eq!(scan(&back[0]),(0,if skip {0} else {cop.len as u64}));
                }
                checks+=1;
            }
        }
    }
    // Simulate both registration orders and both kinds of writer. A previous
    // signal can let the reader retire even if the writer has yet to finish.
    for writer_first in [true,false] {
        for defer in [true,false] {
            for shader in [true,false] {
                let (_home,_gpu,cop)=fixture(Kind::Merges);
                let early=(!writer_first).then(||reader(&cop));
                let used=Used::default();
                if shader {
                    used.render_buffer(&RtBuffer(cop.clone()));
                } else {
                    used.add_ranges(&cop,true,0,[1..8]);
                }
                let writes=used.take();
                std::thread::scope(|s| {
                    s.spawn(|| register_writers(&writes,&command(Some(!shader))));
                });
                let sync=PartSync::default();
                let (_,initial,hold)=sync.filter(writes,defer);
                assert_eq!(initial.is_empty(),defer&&split);
                assert_eq!(!hold.is_empty(),defer&&split);
                let reads=early.unwrap_or_else(||reader(&cop));
                let (_,back,_)=sync.filter(reads,false);
                // Different bytes are changed by the GPU and CPU, then the
                // same byte is changed by both. The CPU should win conflicts.
                unsafe {
                    cop.copy.as_ptr().add(1).write(13);
                    cop.copy.as_ptr().add(2).write(14);
                    cop.home.as_ptr().add(2).write(15);
                }
                assert_eq!(scan(&back[0]),(1,cop.len as u64));
                assert_eq!(&bytes(cop.home,3),&[0,13,15]);
                assert_eq!(cop.copy_in(std::iter::once(0..2)).0,1);
                assert_eq!(&bytes(cop.copy,3),&[0,13,15]);
                assert_eq!(scan(&reader(&cop)[0]),(0,cop.len as u64));
                checks+=1;
            }
        }
    }
    // The failed promotion leaves a stale baseline. A reader must retry the
    // merge before a later CPU write restores the uniform byte.
    let (_home,_gpu,cop)=fixture(Kind::Merges);
    let pending=reader(&cop);
    cop.base.lock().fail_next_allocs=1;
    unsafe {cop.home.as_ptr().add(3).write(12)};
    assert_eq!(cop.copy_in(std::iter::once(0..2)).0,1);
    assert!(cop.force_merge.load(Ordering::SeqCst));
    assert_eq!(scan(&pending[0]),(0,cop.len as u64));
    assert!(matches!(cop.base.lock().pages[0],BasePage::Full(_)));
    unsafe {cop.home.as_ptr().add(3).write(0)};
    assert_eq!(cop.copy_in(std::iter::once(0..2)).0,1);
    assert_eq!(bytes(cop.copy,4),vec![0;4]);
    assert_eq!(scan(&reader(&cop)[0]),(0,cop.len as u64));
    checks+=1;
    let (_home,_gpu,cop)=fixture(Kind::Merges);
    cop.base.lock().fail_next_allocs=1;
    unsafe {cop.copy.as_ptr().add(3).write(42)};
    assert_eq!(cop.merge_back(std::iter::once(0..2)).0,1);
    assert!(cop.force_merge.load(Ordering::SeqCst));
    assert_eq!(scan(&reader(&cop)[0]),(0,cop.len as u64));
    checks+=1;
    // Direct writes via a texture, a pinned initializer, or restore bypass
    // the command buffer. Register while a reader is pending, then merge.
    let (_h3,_g3,direct)=fixture(Kind::Merges);
    let pending=reader(&direct);
    direct.require_merge();
    unsafe {direct.copy.as_ptr().add(7).write(77)};
    assert_eq!(scan(&pending[0]),(1,direct.len as u64));
    assert_eq!(bytes(direct.home,8)[7],77);
    assert_eq!(scan(&reader(&direct)[0]),(0,direct.len as u64));
    checks+=1;
    EXISTING
    println!("PASS: {} cases plus 5 original page tests, readonly={}, part_sync={}",checks,enabled,split);
}
}
fn main(){copied::run()}
"""
tests = tests.replace("EXISTING", "\n    ".join(name + "();" for name in existing))
source = common + "\n".join(body) + tests
source = source.replace('#[cfg(target_env = "ohos")]', "")
source = source.replace('#[cfg(any(target_env = "ohos", test))]', "")
source = source.replace('#[cfg(not(target_env = "ohos"))]', "#[cfg(any())]")
with tempfile.TemporaryDirectory(dir=".") as tmp:
    path = Path(tmp) / "verify.rs"
    binary = Path(tmp) / "verify"
    path.write_text(source)
    subprocess.run(["rustc", "--edition", "2024", "--cfg", "test", "-O", str(path),
                    "-o", str(binary)], check=True)
    for flag in [None, "0", "1"]:
        for part in ["0", "1"]:
            env = dict(os.environ, MINE_PANEL_PART_SYNC=part)
            if flag is None:
                env.pop("MINE_PANEL_READONLY", None)
            else:
                env["MINE_PANEL_READONLY"] = flag
            subprocess.run([str(binary)], env=env, check=True)
