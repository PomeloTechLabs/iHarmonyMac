#!/usr/bin/env python3
"""Instrument a disposable HSM source archive, never a live checkout."""
from pathlib import Path
import shutil
import sys


def prepare(path):
    dest = Path(path).resolve(strict=True)
    here = Path(__file__).resolve().parent
    build = here.parents[2] / "build"
    if (dest.name != "src" or dest.parent.parent != build or
            not (dest.parent / "source.tar").is_file() or (dest / ".git").exists()):
        raise ValueError("expected an isolated build/<run>/src source archive")
    cpp = dest / "harmony/entry/src/main/cpp"
    entry = cpp / "ohos_entry.cpp"
    cmake = cpp / "CMakeLists.txt"
    text = entry.read_text(encoding="utf-8")
    init = "napi_value init(napi_env env, napi_value exports) {"
    anchor = "extern int ikernel_main(int argc, char** argv);"
    if text.count(init) != 1 or text.count(anchor) != 1 or (cpp / "ncp_probe.h").exists():
        raise ValueError("unexpected source or already instrumented")
    text = text.replace(anchor, '#include "ncp_probe.h"\n' + anchor)
    text = text.replace(init, init + "\n  ncp_probe::start_once();")
    shutil.copyfile(here / "ncp_probe.h", cpp / "ncp_probe.h")
    entry.write_text(text, encoding="utf-8", newline="\n")
    with cmake.open("a", encoding="utf-8", newline="\n") as out:
        for target in ("iharmony", "iharmony_runtime"):
            out.write(f"\ntarget_link_libraries({target} PRIVATE ohhidebug)\n")


if __name__ == "__main__":
    prepare(sys.argv[1])
