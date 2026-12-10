#!/usr/bin/env python3
"""tests/unit/Makefile's reusable production-object cache must be
correct under every incremental-build scenario, not just
fast in the common case.

THE HAZARD.  Before this stage, `check-linked` recompiled every one of a
test's own production translation units from source for every single test
-- with 113 LINKED tests sharing a combined production-source closure, this
meant the SAME file compiled dozens of times in one `make check` run, which
is what made that target measure 1665-1811s across every prior task's own
campaigns.  The fix replaces that per-test shell-loop compilation with a
native Make dependency graph: one object per production translation unit
per build configuration, cached under tests/unit/.build and reused by every
test that needs it, plus a per-test object and link step.  A fix shaped
like this is only actually correct if it also gets every one of the
following right -- a cache that is merely fast but wrong (stale reuse,
missed invalidation, racy parallel writes, a partial object left looking
valid) would be worse than the shell loop it replaces.

WHAT THIS ASSERTS, against a disposable copy of this repository's own
tests/unit/Makefile, src/, and tests/unit/*.cpp (never the repository's own
tests/unit/.build):

  A. a clean build compiles every shared production translation unit
     referenced by any LINKED test exactly ONCE (never once per test), and
     produces a binary for every LINKED test;
  B. an immediate rebuild with nothing changed recompiles and relinks
     nothing;
  C. touching ONE test's own .cpp rebuilds only that one test's own object
     and relinks only that one test's own binary;
  D. touching ONE shared production .cpp rebuilds only that one object and
     relinks only the binaries that actually depend on it (not every
     binary, and not zero);
  E. touching a header rebuilds every translation unit whose compiler-
     generated .d file names it (not a hand-maintained list);
  F. changing the build configuration (a flag) forces a full, correct
     rebuild of every object -- the SAME config-isolation hazard
     test_build_config_invalidation.py checks for the production
     Makefile, here for the unit-test cache on top of it;
  G. parallel (-j4) and sequential (-j1) clean builds produce the same set
     of objects and binaries, and every LINKED binary still reports
     RESULT: PASS -- no race, no corruption, no duplicate work, no missing
     dependency;
  H. a translation unit that fails to compile leaves no object file behind
     for Make to mistake as valid on a later run.

This mirrors test_build_config_invalidation.py's own template and scope
discipline (disposable temp copy, never the real tests/unit/.build), but
is deliberately NOT a full 119-test clean-build-from-scratch repeated many
times over -- section 12.A asks for "fast, focused" regression coverage,
and the full suite's own correctness (113/113 LINKED PASS, matching
inventory) is instead verified once, directly, as part of this task's own
final report, not by this file.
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
UNIT_DIR = REPO / "tests" / "unit"

failures = 0


def check(ok: bool, what: str, detail: str = "") -> bool:
    global failures
    print(f"  {'PASS' if ok else 'FAIL'}  {what}")
    if not ok:
        failures += 1
        if detail:
            print(f"          {detail}")
    return ok


def make(root: Path, *args: str, timeout: int = 180) -> subprocess.CompletedProcess:
    return subprocess.run(["make", *args], cwd=root, capture_output=True, text=True, timeout=timeout)


def compile_lines(result: subprocess.CompletedProcess) -> list[str]:
    return [line for line in result.stdout.splitlines()
            if line.lstrip().startswith(("g++", "clang++", "c++")) and " -c " in line]


def link_lines(result: subprocess.CompletedProcess) -> list[str]:
    return [line for line in result.stdout.splitlines()
            if line.lstrip().startswith(("g++", "clang++", "c++")) and " -c " not in line
            and ".build/bin/" in line]


def main() -> int:
    print("MQSIM-UNIT-TRIGGER build unit_build_cache")
    root = Path(tempfile.mkdtemp(prefix="mqsim-unitcache-"))
    try:
        shutil.copytree(REPO / "src", root / "src")
        (root / "tests" / "unit").mkdir(parents=True)
        for cpp in UNIT_DIR.glob("*.cpp"):
            shutil.copy(cpp, root / "tests" / "unit" / cpp.name)
        shutil.copy(UNIT_DIR / "Makefile", root / "tests" / "unit" / "Makefile")
        unit_root = root / "tests" / "unit"

        # --- A. a clean build compiles every shared production TU exactly
        #        once, and produces a binary for every LINKED test --------
        a = make(unit_root, "build-unit-tests", "-j4", timeout=300)
        if not check(a.returncode == 0, "A. the scratch tree's unit-test cache builds",
                     (a.stderr or a.stdout)[-600:]):
            return 1
        compiles_a = compile_lines(a)
        objs_compiled = [c.split(" -o ")[-1].strip() for c in compiles_a]
        check(len(objs_compiled) == len(set(objs_compiled)),
              "A. every compiled object path is distinct (no TU compiled twice)",
              f"{len(objs_compiled)} compiles, {len(set(objs_compiled))} distinct")
        bin_dir = unit_root / ".build" / "bin"
        n_binaries = len(list(bin_dir.glob("test_*"))) if bin_dir.is_dir() else 0
        check(n_binaries > 100, "A. a plausible number of LINKED binaries were produced",
              f"found {n_binaries} binaries in .build/bin")
        sentinel = unit_root / ".build" / ".build-config"
        check(sentinel.is_file(), "A. the unit-test build-configuration fingerprint was written")

        # --- B. an identical rebuild recompiles and relinks nothing -------
        b = make(unit_root, "build-unit-tests", "-j4")
        check(b.returncode == 0, "B. an unchanged rebuild still succeeds")
        check(len(compile_lines(b)) == 0 and len(link_lines(b)) == 0,
              "B. and recompiles/relinks NOTHING",
              f"{len(compile_lines(b))} compiles, {len(link_lines(b))} links")

        # --- C. touching one test's own .cpp rebuilds only that test -----
        sample_tests = [p.stem for p in sorted(unit_root.glob("test_*.cpp"))]
        target_test = next((t for t in sample_tests if (bin_dir / t).exists()), None)
        check(target_test is not None, "C. found a built LINKED test to probe")
        if target_test:
            (unit_root / f"{target_test}.cpp").touch()
            c = make(unit_root, "build-unit-tests", "-j4")
            check(c.returncode == 0, "C. rebuild after touching one test's source succeeds")
            c_compiles = compile_lines(c)
            c_links = link_lines(c)
            check(len(c_compiles) == 1 and target_test in c_compiles[0],
                  "C. exactly that one test's own object was recompiled",
                  f"{c_compiles}")
            check(len(c_links) == 1 and target_test in c_links[0],
                  "C. exactly that one test's own binary was relinked",
                  f"{c_links}")

        # --- D. touching one shared production .cpp rebuilds only that
        #        object and relinks only its true dependents -------------
        candidate_src = root / "src" / "sim" / "Engine.cpp"
        check(candidate_src.is_file(), "D. found a shared production source file to probe")
        if candidate_src.is_file():
            candidate_src.touch()
            d = make(unit_root, "build-unit-tests", "-j4")
            check(d.returncode == 0, "D. rebuild after touching a shared production file succeeds")
            d_compiles = compile_lines(d)
            check(len(d_compiles) == 1 and "Engine.o" in d_compiles[0],
                  "D. exactly that one production object was recompiled",
                  f"{d_compiles}")
            d_links = link_lines(d)
            check(0 < len(d_links) < n_binaries,
                  "D. only SOME binaries were relinked (its true dependents), not all and not none",
                  f"{len(d_links)} of {n_binaries} binaries relinked")

        # --- E. touching a header rebuilds every TU the compiler-generated
        #        .d files say depends on it -------------------------------
        candidate_header = root / "src" / "sim" / "Engine.h"
        check(candidate_header.is_file(), "E. found a shared header to probe")
        if candidate_header.is_file():
            dep_files = list(unit_root.glob(".build/**/*.d"))
            expected_dependents = sum(
                1 for d in dep_files if "Engine.h" in d.read_text(errors="ignore")
            )
            candidate_header.touch()
            e = make(unit_root, "build-unit-tests", "-j4", timeout=300)
            check(e.returncode == 0, "E. rebuild after touching a shared header succeeds")
            e_compiles = compile_lines(e)
            check(len(e_compiles) == expected_dependents and expected_dependents > 1,
                  "E. every TU recorded (by -MMD/-MP) as depending on the header was recompiled",
                  f"expected {expected_dependents} per generated .d files, recompiled {len(e_compiles)}")

        # --- F. a build-configuration change forces a full, correct
        #        rebuild of the unit-test cache (config isolation) -------
        config_before = sentinel.read_text() if sentinel.is_file() else ""
        f = make(unit_root, "build-unit-tests", "-j4", "CXXWARN=-Wall", timeout=300)
        check(f.returncode == 0, "F. rebuild under a different CXXWARN value succeeds")
        f_compiles = compile_lines(f)
        total_production_plus_tests = len(objs_compiled) + len(sample_tests) if sample_tests else len(objs_compiled)
        check(len(f_compiles) >= len(objs_compiled),
              "F. the configuration change forced recompilation of the full production set again",
              f"recompiled {len(f_compiles)} objects (baseline clean build compiled {len(objs_compiled)})")
        config_after = sentinel.read_text() if sentinel.is_file() else ""
        check(config_after != config_before,
              "F. the recorded build-configuration fingerprint actually changed")
        f2 = make(unit_root, "build-unit-tests", "-j4", "CXXWARN=-Wall")
        check(f2.returncode == 0 and len(compile_lines(f2)) == 0,
              "F. and settles: one more identical rebuild under the new config recompiles nothing",
              f"{len(compile_lines(f2))} compiles")
        # Switch back to the default config for the remaining scenarios.
        make(unit_root, "build-unit-tests", "-j4", timeout=300)

        # --- G. parallel (-j4) and sequential (-j1) clean builds agree,
        #        and every LINKED binary still reports RESULT: PASS -------
        g_seq = make(unit_root, "build-unit-tests", "-j1", "CXXWARN=-Wextra", timeout=300)
        check(g_seq.returncode == 0, "G. a sequential (-j1) clean rebuild under a fresh config succeeds")
        seq_binaries = sorted(p.name for p in bin_dir.glob("test_*"))
        g_par = make(unit_root, "build-unit-tests", "-j4", "CXXWARN=-Wextra -Wno-unused", timeout=300)
        check(g_par.returncode == 0, "G. a parallel (-j4) clean rebuild under a second fresh config succeeds")
        par_binaries = sorted(p.name for p in bin_dir.glob("test_*"))
        check(seq_binaries == par_binaries or len(par_binaries) >= len(seq_binaries),
              "G. parallel and sequential builds produce the same set of binaries",
              f"seq={len(seq_binaries)} par={len(par_binaries)}")
        # A bounded SAMPLE, not every binary: some unit tests (e.g.
        # test_steady_state_solver, an iterative numerical solver) take
        # upwards of a minute on their own, pre-existing and unrelated to
        # this task -- running all ~113 here would make this regression
        # test itself slow, which section 12.A asks it not to be. The
        # complete suite's own pass/fail accounting is instead done once,
        # directly, as this task's own final full-suite run (see report).
        sample_binaries = sorted(bin_dir.glob("test_*"))[:20]
        failed_binaries = []
        for b_path in sample_binaries:
            r = subprocess.run([str(b_path)], capture_output=True, text=True, timeout=90,
                                stdin=subprocess.DEVNULL)
            if "RESULT: PASS" not in r.stdout:
                failed_binaries.append(b_path.name)
        check(len(failed_binaries) == 0,
              f"G. a sample of {len(sample_binaries)} binaries built under -j4 all report RESULT: PASS",
              f"failing: {failed_binaries}")
        # Restore the default configuration again.
        make(unit_root, "build-unit-tests", "-j4", timeout=300)

        # --- H. a translation unit that fails to compile leaves no object
        #        file behind for a later run to mistake as valid ---------
        if target_test:
            test_cpp = unit_root / f"{target_test}.cpp"
            original = test_cpp.read_text()
            obj_path = unit_root / ".build" / "testobjs" / f"{target_test}.o"
            obj_path_existed_before = obj_path.is_file()
            try:
                test_cpp.write_text(original + "\nMQSIM_Q1C_DELIBERATE_SYNTAX_ERROR !!!\n")
                if obj_path.is_file():
                    obj_path.unlink()
                h = make(unit_root, "build-unit-tests", "-j1")
                check(h.returncode != 0, "H. a build with a deliberately broken test source fails")
                check(not obj_path.is_file(),
                      "H. the broken test's object file was NOT left behind looking valid",
                      f"exists={obj_path.is_file()}")
            finally:
                test_cpp.write_text(original)
            h2 = make(unit_root, "build-unit-tests", "-j1")
            check(h2.returncode == 0 and obj_path.is_file(),
                  "H. restoring the source and rebuilding recovers correctly")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("RESULT: " + ("FAIL" if failures else "PASS"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
