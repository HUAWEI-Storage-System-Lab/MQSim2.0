#!/usr/bin/env python3
"""Switching build CONFIGURATION must never silently mix objects.

THE HAZARD.  `-MMD`/`-MP` (see the top-level Makefile's own comment) make
`make` correct about SOURCE and HEADER changes: editing a header recompiles
exactly the translation units whose `.d` file names it.  What that mechanism
cannot see is the COMPILER or its FLAGS changing.  Before this stage, running
`make` (whatever its CXXFLAGS happened to be) and then `make OPTFLAGS=-O0`
with no source edit left every existing `.o` looking perfectly up to date to
ordinary Make -- which would silently relink a binary containing objects
built under a DIFFERENT configuration than the one just requested, with
nothing to say so. This test exercises exactly that scenario
("Switching from -O0 to -O2", "Switching from -O2 to -O0", ... "Changing
compiler").

WHAT THIS ASSERTS.  Against a real, temporary copy of this repository's own
`src/` and `Makefile` (never the repository's own `build/` or `./MQSim`):

  A. a clean build compiles every translation unit;
  B. an immediate rebuild with an IDENTICAL configuration recompiles NOTHING
     (the fix must not turn every build into a full rebuild);
  C. switching OPTFLAGS (-O2 -> -O0, via `make debug`) forces a FULL rebuild
     -- every object, not a silent partial one;
  D. switching back (-O0 -> -O2) forces a FULL rebuild again;
  E. changing CC's own value (simulating a toolchain switch, without
     requiring a second real compiler to be installed) forces a FULL
     rebuild;
  F. after any of the above, a further identical rebuild again recompiles
     nothing -- the mechanism settles, it does not perpetually invalidate.

This mirrors tests/build/test_stale_object_detection.py's own template and
scope discipline: everything happens in a disposable temp directory holding
copies of `src/` and `Makefile`; the repository's own `build/` and `MQSim`
are never touched.
"""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent

failures = 0


def check(ok: bool, what: str, detail: str = "") -> bool:
    global failures
    print(f"  {'PASS' if ok else 'FAIL'}  {what}")
    if not ok:
        failures += 1
        if detail:
            print(f"          {detail}")
    return ok


def make(root: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["make", *args], cwd=root, capture_output=True, text=True)


def compile_count(result: subprocess.CompletedProcess) -> int:
    """How many distinct translation units this invocation actually compiled."""
    return sum(1 for line in result.stdout.splitlines()
               if line.lstrip().startswith(("g++", "clang++")) and " -c " in line)


def main() -> int:
    print("MQSIM-UNIT-TRIGGER build build_config_invalidation")
    root = Path(tempfile.mkdtemp(prefix="mqsim-buildcfg-"))
    try:
        shutil.copytree(REPO / "src", root / "src")
        shutil.copy(REPO / "Makefile", root / "Makefile")
        (root / "tests" / "build").mkdir(parents=True)
        shutil.copy(HERE / "stale_check.py", root / "tests" / "build" / "stale_check.py")

        # --- A. a clean build compiles every translation unit -----------------
        total_sources = sum(1 for _ in (root / "src").rglob("*.cpp"))
        a = make(root, "-j8")
        if not check(a.returncode == 0, "A. the scratch tree builds",
                     (a.stderr or a.stdout)[-400:]):
            return 1
        n_a = compile_count(a)
        check(n_a == total_sources,
              f"A. a clean build compiles every one of the {total_sources} translation units",
              f"compiled {n_a}")
        sentinel = root / "build" / ".build-config"
        check(sentinel.is_file(), "A. the build-configuration fingerprint was written")
        config_a = sentinel.read_text() if sentinel.is_file() else ""
        check("-O2" in config_a, "A. the default configuration recorded is optimized (-O2)",
              config_a)

        # --- B. an identical rebuild recompiles nothing ------------------------
        b = make(root, "-j8")
        check(b.returncode == 0, "B. an unchanged rebuild still succeeds")
        n_b = compile_count(b)
        check(n_b == 0, "B. and recompiles NOTHING (the fix is not a full-rebuild-every-time tax)",
              f"compiled {n_b}")

        # --- C. switching to `make debug` (-O0 -g) forces a FULL rebuild -------
        c = make(root, "debug", "-j8")
        check(c.returncode == 0, "C. `make debug` succeeds")
        n_c = compile_count(c)
        check(n_c == total_sources,
              "C. switching optimization level recompiles EVERY object, not a silent partial mix",
              f"compiled {n_c} of {total_sources}")
        config_c = sentinel.read_text() if sentinel.is_file() else ""
        check("-O0" in config_c and "-g" in config_c,
              "C. the recorded configuration now reflects the debug build",
              config_c)
        check(config_c != config_a,
              "C. the fingerprint actually changed (proving B's zero-recompile wasn't just a no-op bug)")

        # --- D. switching back (-O0 -> -O2) forces a FULL rebuild again --------
        d = make(root, "-j8")
        check(d.returncode == 0, "D. switching back to the default succeeds")
        n_d = compile_count(d)
        check(n_d == total_sources,
              "D. switching back to -O2 recompiles EVERY object again",
              f"compiled {n_d} of {total_sources}")
        config_d = sentinel.read_text() if sentinel.is_file() else ""
        check("-O2" in config_d and "-g" not in config_d.split("CXXFLAGS=")[1].split("DEPFLAGS=")[0],
              "D. the recorded configuration is back to the optimized build",
              config_d)

        # --- E. a changed CC value (simulated toolchain switch) also forces a
        #        full rebuild, without needing a second real compiler installed.
        e = make(root, "-j8", 'CC=g++ -DMQSIM_Q1A_TOOLCHAIN_PROBE')
        check(e.returncode == 0, "E. a build with a different CC value succeeds")
        n_e = compile_count(e)
        check(n_e == total_sources,
              "E. a changed CC value recompiles EVERY object (toolchain switch, not just -O level)",
              f"compiled {n_e} of {total_sources}")

        # --- F. the mechanism settles: one more identical rebuild recompiles
        #        nothing, whichever configuration we ended on.
        f = make(root, "-j8", 'CC=g++ -DMQSIM_Q1A_TOOLCHAIN_PROBE')
        check(f.returncode == 0, "F. repeating the exact same configuration succeeds")
        n_f = compile_count(f)
        check(n_f == 0,
              "F. and recompiles nothing once settled -- the mechanism does not thrash",
              f"compiled {n_f}")

        # A brief, deliberate pause -- not a generic wait-and-hope sleep --
        # before the one check that depends on wall-clock mtime comparison
        # rather than file existence. This test exercises many full
        # rebuilds back to back; `make stale-check` compares object
        # mtimes against header mtimes at GNU Make 3.81's own one-second
        # granularity (see stale_check.py's own docstring), and an object
        # built in the SAME wall-clock second as a header it depends on
        # reads as "not older" and is flagged -- a PRE-EXISTING,
        # independent limitation of this toolchain (not of the
        # build-config mechanism steps A-F above, which this sleep does
        # not protect and does not need to: those are judged by whether
        # files were compiled at all, never by comparing mtimes).
        time.sleep(1.1)
        stale = make(root, "stale-check")
        check(stale.returncode == 0,
              "the tree is also reported trustworthy by the pre-existing stale-check target",
              stale.stdout[-300:])
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("RESULT: " + ("FAIL" if failures else "PASS"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
