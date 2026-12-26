#!/usr/bin/env python3
"""Differential test of the prepared reims-vgpu OHOS page scanner.

Run from the project root after gpu/build-ohos.sh has applied the patches:
    python3 tools/macos/check_reims_page_scan.py [build/gpu-src/reims-vgpu] [--check-ohos]

Requires rustc with edition 2024 and a host linker. --check-ohos additionally
compiles an object with the aarch64-unknown-linux-ohos Rust standard library.
The native tests exercise mapping and merge logic in isolation, not Vulkan.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

DEFAULT = Path(__file__).resolve().parents[2] / "build/gpu-src/reims-vgpu"
COPIED = Path("crates/reims-vgpu-vulkan/src/rt_platform/copied.rs")


def extract(source):
    """Keep the implementation verbatim except for a test hook around whole()."""
    def span(start, end):
        if source.count(start) != 1:
            raise ValueError(f"Expected one {start!r} in prepared copied.rs")
        i = source.index(start)
        return source[i:source.index(end, i)]

    def function(start):
        return span(start, "\n}\n") + "\n}\n"

    if source.count("mod page_scan {") != 1:
        raise ValueError("Apply reims-ohos-par-scan.patch to the prepared source first")
    parts = [
        span("const CHUNK: usize =", "const USAGE_READ: u64 ="),
        "#[derive(Clone, Copy, Debug, PartialEq, Eq)]",
        span("pub(super) enum Kind {", "impl Kind {"),
        span("pub(super) struct CopyUse {", "impl Ranges {"),
        function("impl Ranges {"),
        function("pub(super) fn writes(copies:"),
        function("pub(super) fn copy_in(copies:"),
        function("fn merge_back(copies:"),
        span("const SPARE_PAGE_CAP:", "impl Drop for Copied {"),
        span("impl Copied {", "#[cfg(test)]\nmod tests {"),
    ]
    return "\n".join(parts).replace("mod page_scan {", "mod real_page_scan {")


# Replace only runtime services that require a graphics device. Preserve the
# actual dispatch, ranges, page comparisons, stores and worker.
PRELUDE = r"""
#![allow(dead_code)]
mod os {
    pub struct OsClock;
    impl OsClock {
        pub fn new() -> Self { Self }
        pub fn now_mono(&self) {}
    }
}
mod answer {
    pub fn count_kind(_: ()) {}
    pub fn count_kind_by(_: (), _: u64) {}
}
mod copied {
use std::{cell::Cell, ops::Range, ptr::NonNull, sync::{Arc, Barrier}};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
mod rt { pub struct Block; }
mod log {
    macro_rules! info { ($($arg:tt)*) => {{}} }
    pub(crate) use info;
}
type NoCopyDeallocator = Box<dyn FnOnce() + Send>;
struct Mutex<T>(std::sync::Mutex<T>);
impl<T> Mutex<T> {
    fn new(v: T) -> Self { Self(std::sync::Mutex::new(v)) }
    fn lock(&self) -> std::sync::MutexGuard<'_, T> { self.0.lock().unwrap() }
}
trait ToU64 { fn to_u64(self) -> u64; }
impl ToU64 for usize { fn to_u64(self) -> u64 { self as u64 } }
const COMMITS_CODES: [(); 1] = [()];
const IN_BYTES_CODE: () = ();
const BACK_BYTES_CODE: () = ();
const SKIPPED_AT_RESET_CODE: () = ();
static SKIPPED_AT_RESET_SAID: AtomicBool = AtomicBool::new(false);
fn kind_at(_: Kind) -> usize { 0 }
fn synced(_: (), _: u64, _: &crate::os::OsClock, _: ()) {}
#[derive(Default)]
struct Tally { kinds: [(bool,); 1], written: u64 }
impl Tally {
    fn note(&mut self, _: &Copied, bytes: (u64, u64), _: (&crate::os::OsClock, ())) {
        assert!(RESULT.replace(Some(bytes)).is_none(), "more than one sync for one mapping");
    }
    fn count(&self, _: bool) {}
}

thread_local! {
    static SERIAL: Cell<bool> = Cell::new(false);
    static HIT: Cell<Option<bool>> = Cell::new(None);
    static RESULT: Cell<Option<(u64, u64)>> = Cell::new(None);
}
mod page_scan {
    use super::*;
    pub(super) fn whole(c: &Arc<Copied>, back: bool) -> Option<(u64, u64)> {
        if SERIAL.get() { return None; }
        let result = real_page_scan::whole(c, back);
        HIT.set(Some(result.is_some()));
        result
    }
}
"""


CHECKS = r"""
// Drop the mapping before its backing allocations. Neither Vec changes size.
struct Mapping {
    copied: Arc<Copied>,
    home: Vec<u64>,
    gpu: Vec<u64>,
}

impl Mapping {
    fn new(pages: usize, kind: Kind) -> Self {
        let len = pages * CHUNK;
        let mut home = vec![0u64; pages * WORDS];
        let mut gpu = vec![0u64; pages * WORDS];
        for (i, v) in home.iter_mut().enumerate() {
            *v = match (i / WORDS) % 3 {
                0 => 0,
                1 => u64::MAX,
                _ => (i as u64).wrapping_mul(0x1234_5678_7654_3211),
            };
        }
        // SAFETY: separate aligned buffers remain live and fixed throughout all syncs.
        let copied = unsafe {
            Copied::new(NonNull::new(home.as_mut_ptr().cast()).unwrap(), len, kind,
                        (NonNull::new(gpu.as_mut_ptr().cast()).unwrap(), len, None))
        }.unwrap();
        Self { copied: Arc::new(copied), home, gpu }
    }

    fn sync(&self, serial: bool, back: bool, range: &Ranges, reset: bool) -> Option<(u64, u64)> {
        SERIAL.set(serial);
        HIT.set(None);
        RESULT.set(None);
        let use_ = CopyUse { copied: self.copied.clone(), writes: range.clone(), reads: Ranges::EMPTY };
        if back { merge_back(&[use_], reset); } else { copy_in(&[use_]); }
        RESULT.get()
    }

    fn check(&self, other: &Self) {
        assert!(self.home == other.home, "home bytes diverged");
        assert!(self.gpu == other.gpu, "GPU copy diverged");
        let a = self.copied.base.lock();
        let b = other.copied.base.lock();
        assert_eq!(a.pages.len(), b.pages.len());
        for (i, (x, y)) in a.pages.iter().zip(&b.pages).enumerate() {
            match (x, y) {
                (BasePage::Uniform(x), BasePage::Uniform(y)) => assert_eq!(x, y),
                (BasePage::Full(x), BasePage::Full(y)) => assert!(x == y, "changed page {i}"),
                _ => panic!("baseline representation diverged at page {i}"),
            }
        }
    }
}

const PAGES: usize = 2 * 1024 * 1024 / CHUNK;

fn guards() {
    for (pages, kind) in [(PAGES - 1, Kind::Merges), (PAGES, Kind::Drops),
                          (PAGES, Kind::Unchanging { copy_on_write: false })] {
        let m = Mapping::new(pages, kind);
        for back in [false, true] {
            assert!(real_page_scan::whole(&m.copied, back).is_none());
        }
    }
    let mut m = Mapping::new(PAGES, Kind::Merges);
    m.home[0] = 1;
    m.home[WORDS] = 2;
    let mut one = Ranges::EMPTY;
    one.add(0..8);
    assert_eq!(m.sync(false, false, &one, false), Some((1, CHUNK as u64)));
    assert_eq!((HIT.get(), m.gpu[0], m.gpu[WORDS]), (None, 1, u64::MAX));
    m.gpu[0] = 3;
    assert_eq!(m.sync(false, true, &Ranges::All, true), None);
    assert_eq!((HIT.get(), m.home[0]), (None, 1));
    assert_eq!(m.sync(false, true, &one, false), Some((1, CHUNK as u64)));
    assert_eq!((HIT.get(), m.home[0], m.home[WORDS]), (None, 3, 2));
    // Never invoke a serial store on the intentionally malformed fixture.
    m.copied.base.lock().pages.pop().unwrap();
    for back in [false, true] {
        assert!(real_page_scan::whole(&m.copied, back).is_none());
    }
}

// Four cases in both directions: clean, every byte changed, sparse boundary
// writes and conflicting CPU/GPU bytes. Repeat on the same baseline.
fn compare(pages: usize, start: Option<Arc<Barrier>>, enabled: bool) -> (usize, usize) {
    let mut serial = Mapping::new(pages, Kind::Merges);
    let mut actual = Mapping::new(pages, Kind::Merges);
    let mut hits = [0usize; 8];
    let mut misses = 0;
    let words = pages * WORDS;
    let split = (pages / 2) * WORDS;
    if let Some(barrier) = &start { barrier.wait(); }
    for round in 0..8 {
        for case in 0..8 {
            let back = case % 2 != 0;
            for map in [&mut serial, &mut actual] {
                let src = if back { &mut map.gpu } else { &mut map.home };
                match case / 2 {
                    0 => {}
                    1 => src.iter_mut().for_each(|word| *word = !*word),
                    2 => for i in [0, WORDS - 1, split - 1, split, words - 1] {
                        src[i] ^= 0x0100_0000_0000_0080;
                    }
                    _ => for i in [round, split + round, words - 1 - round] {
                        map.home[i] ^= 0x0000_12aa;
                        map.gpu[i] ^= 0x0078_00bb;
                    }
                }
            }
            let expected = serial.sync(true, back, &Ranges::All, false);
            let got = actual.sync(false, back, &Ranges::All, false);
            assert_eq!(got, expected, "round {round} case {case}");
            assert_eq!(got.unwrap().1, (words * 8) as u64);
            if round == 0 && case < 4 {
                assert_eq!(got.unwrap().0, if case < 2 { 0 } else { (words * 8) as u64 });
            }
            match HIT.get() {
                Some(true) => hits[case] += 1,
                Some(false) => misses += 1,
                None => panic!("whole-block dispatch was skipped"),
            }
            serial.check(&actual);
        }
    }
    if !enabled { assert_eq!(hits, [0; 8]); }
    if enabled && start.is_none() {
        assert!(hits.iter().all(|&v| v > 0), "unexercised parallel case: {hits:?}");
    }
    (hits.iter().sum(), misses)
}

pub fn run() {
    let enabled = std::env::args().nth(1).unwrap() == "default";
    let (mut hits, mut misses) = compare(PAGES, None, enabled);
    guards();
    if enabled {
        let start = Arc::new(Barrier::new(4));
        let jobs: Vec<_> = (0..4).map(|i| {
            let start = start.clone();
            std::thread::spawn(move || compare(PAGES + i, Some(start), true))
        }).collect();
        for job in jobs {
            let (h, m) = job.join().unwrap();
            hits += h;
            misses += m;
        }
    }
    println!("PASS {}: {hits} parallel, {misses} serial fallbacks", std::env::args().nth(1).unwrap());
}
}
fn main() { copied::run(); }
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, nargs="?", default=DEFAULT,
                        help="Prepared reims-vgpu root or copied.rs")
    parser.add_argument("--check-ohos", action="store_true", help="Also compile an OHOS ARM64 object")
    parser.add_argument("--linker", help="Host linker path for rustc, if needed")
    args = parser.parse_args()
    path = args.source / COPIED if args.source.is_dir() else args.source
    try:
        extracted = extract(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        parser.error(f"{path}: {exc}")
    rustc = [os.environ.get("RUSTC", "rustc"), "--edition=2024", "-Copt-level=2",
             "-Dunused_must_use", "-Dunsafe_op_in_unsafe_fn"]
    with tempfile.TemporaryDirectory(prefix="reims-page-scan-") as tmp:
        rs = Path(tmp) / "scan.rs"
        exe = Path(tmp) / ("scan.exe" if os.name == "nt" else "scan")
        code = PRELUDE + extracted + CHECKS
        if args.check_ohos:
            rs.write_text(code, encoding="utf-8")
            subprocess.run(rustc + ["--target=aarch64-unknown-linux-ohos", "--emit=obj", str(rs)],
                           cwd=tmp, check=True, timeout=120)
        # Select the same OHOS code on the host without spoofing target_arch or target_env.
        rs.write_text(code.replace('target_env = "ohos"', "page_scan_ohos"), encoding="utf-8")
        linker = [f"-Clinker={args.linker}"] if args.linker else []
        subprocess.run(rustc + ["--cfg=page_scan_ohos", *linker, str(rs), "-o", str(exe)],
                       cwd=tmp, check=True, timeout=120)
        env = os.environ.copy()
        env.pop("MINE_PANEL_PAR_SCAN", None)
        env.pop("MINE_PANEL_SNAPSHOT_ALL", None)
        # The reader caches its configuration for the process lifetime.
        for mode, options in [("default", {}), ("disabled", {"MINE_PANEL_PAR_SCAN": "0"}),
                              ("snapshot", {"MINE_PANEL_SNAPSHOT_ALL": "1"})]:
            subprocess.run([str(exe), mode], env={**env, **options}, cwd=tmp, check=True, timeout=60)


if __name__ == "__main__":
    main()
