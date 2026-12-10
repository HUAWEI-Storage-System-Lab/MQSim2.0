#!/usr/bin/env python3
"""`make stale-check` must catch the objects GNU Make cannot see as stale.

THE HAZARD.  macOS ships GNU Make 3.81, which compares modification times at
one-second granularity and treats "not older than" as up to date.  Any operation
that rewrites a working-tree file's mtime without an edit — `git stash push` and
`pop`, `checkout`, `rebase`, `merge` — can land that file in the same second as
objects built moments earlier.  Make then skips those objects, reports nothing to
do, and leaves a binary assembled from two versions of one header.

Reproduced in Stage 6B.0 on a scratch tree: a member added to `DeviceStats`,
built (29 objects recompiled), `git stash push`, rebuilt (**21**), `git stash
pop`, rebuilt (**16**) — and the binary differed from a clean build of the
identical source.  The same mechanism produced the segfaulting binary in Stage
5G/F12 and the stale instrumented binary in F11.

WHAT THIS ASSERTS.  Not that the hazard is gone — it is a property of the
toolchain and it is not.  What is asserted is that the detector **sees** it:

  A. a freshly and cleanly built tree passes;
  B. a tree where a header's mtime equals its object's — the exact blind spot —
     fails, and fails naming that header;
  C. make itself does **not** catch case B, which is what makes the detector
     worth having;
  D. the tree passes again once rebuilt.

The test builds in a temporary copy of `src/` and never touches the repository's
own `build/` directory or binary.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent

failures = 0


def check(ok: bool, what: str, detail: str = "") -> bool:
    global failures
    if ok:
        print(f"  PASS  {what}")
    else:
        failures += 1
        print(f"  FAIL  {what}")
        if detail:
            print(f"          {detail}")
    return ok


def make(root: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["make", *args], cwd=root, capture_output=True, text=True)


def main() -> int:
    print("MQSIM-UNIT-TRIGGER build stale_object_detection")
    root = Path(tempfile.mkdtemp(prefix="mqsim-stale-"))
    try:
        shutil.copytree(REPO / "src", root / "src")
        shutil.copy(REPO / "Makefile", root / "Makefile")
        (root / "tests" / "build").mkdir(parents=True)
        shutil.copy(HERE / "stale_check.py", root / "tests" / "build" / "stale_check.py")

        built = make(root, "-j8")
        if not check(built.returncode == 0, "the scratch tree builds",
                     (built.stderr or built.stdout)[-400:]):
            return 1

        # --- A. a cleanly built tree is trustworthy ---------------------------
        a = make(root, "stale-check")
        check(a.returncode == 0,
              "A. a freshly built tree reports no stale object",
              a.stdout[-300:])

        # --- B. the blind spot: prerequisite mtime EQUAL to the object's ------
        header = root / "src" / "ssd" / "Stats.h"
        obj = root / "build" / "ssd" / "Stats.o"
        if not check(header.is_file() and obj.is_file(),
                     "the probe header and its object both exist"):
            return 1
        header.write_text(header.read_text() + "// stale-detection probe\n")
        st = obj.stat()
        os.utime(header, (st.st_atime, st.st_mtime))   # exactly equal — make is blind here

        b = make(root, "stale-check")
        check(b.returncode != 0,
              "B. an equal-mtime prerequisite is reported as stale",
              f"exit {b.returncode}: {b.stdout[-300:]}")
        check("Stats.h" in b.stdout,
              "B. and the report names the header responsible",
              b.stdout[-300:])

        # --- C. make itself does not see all of it ---------------------------
        dry = make(root, "-n")
        would = sum(1 for l in dry.stdout.splitlines() if l.startswith("g++") and " -c " in l)
        full = sum(1 for l in (root / "build").rglob("*.d")
                   if "Stats.h" in l.read_text(errors="replace"))
        check(would < full,
              "C. make would recompile fewer objects than depend on the header, "
              "which is the blind spot this detector exists for",
              f"make would rebuild {would}, {full} objects depend on it")

        # --- D. trustworthy again after a rebuild -----------------------------
        make(root, "clean")
        rebuilt = make(root, "-j8")
        check(rebuilt.returncode == 0, "D. the tree rebuilds cleanly")
        d = make(root, "stale-check")
        check(d.returncode == 0, "D. and reports no stale object again", d.stdout[-300:])
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("RESULT: " + ("FAIL" if failures else "PASS"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
