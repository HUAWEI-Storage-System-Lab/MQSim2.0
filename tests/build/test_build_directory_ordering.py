#!/usr/bin/env python3
"""Compilation must be ordered after the creation of the directory it writes into.

`all: checkdirs MQSim` is not an ordering.  It makes the two siblings of one
goal, so under `make -j` a compile may legally start before, or alongside, the
`mkdir -p` that creates its output directory.  Nothing prevented that except how
fast mkdir is.  The same missing edge also broke a build with no concurrency at
all: `make build/ssd/FTL.o` on a tree with no build/ failed with

    error: unable to open output file 'build/ssd/FTL.o': 'No such file or directory'

because the object's rule did not require the directory to exist.  That single
target is the whole defect with the timing removed, which is why it is the
differential this test rests on - it decides the question without a stopwatch.

What is asserted:

  A. CLEAN PARALLEL BUILD   `make -j` from no build/ at all succeeds
  B. ORDERING               structurally: every object carries the build
                            directories as order-only prerequisites;
                            differentially: one object target builds on a bare
                            tree here and fails against the previous graph;
                            under load: with the directory rule deliberately
                            slowed and more job slots than directories, every
                            mkdir still precedes every compile
  C. PARALLELISM PRESERVED  structurally: no object depends on another object,
                            and the directories appear only as order-only
                            prerequisites, so nothing serialises the compiles;
                            plus a fixture in which concurrent compiles are
                            observed to overlap
  D. DIRECTORY MTIME        touching the build directories rebuilds nothing,
                            which is what "order-only" buys
  E. NO-OP BUILD            a second make with no source change compiles nothing
  F. CLEAN                  make clean leaves no build tree, objects, dependency
                            files or binary

Everything runs in temporary copies of `src/` plus the repository's own Makefile,
so the Makefile under test is the real one while the repository and the
developer's build tree are untouched.  See buildprobe.py for why timestamps are
normalised.  Several full builds of a copy are needed; the whole test takes about
twenty seconds on a ten-core machine.

Run:  python3 tests/build/test_build_directory_ordering.py
"""
from __future__ import annotations

import os
import pathlib
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from buildprobe import BuildTree, jobs  # noqa: E402

# An object in a nested module directory: build/nvm_chip/FlashMemory also matches
# the build/nvm_chip pattern rule, so it is the case a per-rule directory
# prerequisite gets wrong and the one worth naming explicitly.
NESTED_OBJECT = "build/nvm_chip/FlashMemory/Die.o"

# The ordering edge under test, as the Makefile spells it.
ORDER_EDGE = "$(OBJ): | $(BUILD_DIR)"

# The shape the Makefile had before: directory creation as a sibling goal.
SIBLING_GOAL_FORM = """.PHONY: checkdirs
checkdirs: $(BUILD_DIR)
all: checkdirs
"""

failures: list[str] = []


def check(condition: bool, what: str) -> bool:
    print(f"  {'PASS' if condition else 'FAIL'}  {what}")
    if not condition:
        failures.append(what)
    return bool(condition)


def database(root: pathlib.Path) -> str:
    """GNU make's own rule database for this tree."""
    return subprocess.run(["make", "-p", "-n"], cwd=root,
                          capture_output=True, text=True).stdout


def rule_line(db: str, target: str) -> str:
    for line in db.splitlines():
        if line.startswith(target + ":"):
            return line
    return ""


def order_only(line: str) -> list[str]:
    return line.split("|")[-1].split() if "|" in line else []


def without_order_edge(makefile: pathlib.Path) -> bool:
    """Rewrite a copied Makefile back into the pre-fix shape: no order-only
    prerequisite, directory creation hung off the default goal instead.  Returns
    whether the edge was there to remove, so a Makefile that never had it is
    reported as a failed check rather than as a traceback."""
    text = makefile.read_text()
    had = ORDER_EDGE in text
    makefile.write_text(text.replace(ORDER_EDGE, "") + SIBLING_GOAL_FORM)
    return had


def slow_the_directory_rule(makefile: pathlib.Path, seconds: int = 1) -> bool:
    """Widen the window the old graph permitted, without changing anything else."""
    text = makefile.read_text()
    old = "$(BUILD_DIR):\n\tmkdir -p $@\n"
    if text.count(old) != 1:
        return False
    makefile.write_text(text.replace(old, f"$(BUILD_DIR):\n\tsleep {seconds} && mkdir -p $@\n"))
    return True


# --------------------------------------------------------------------------
# C, second half: a fixture in which overlap is observed rather than timed
# --------------------------------------------------------------------------

CONCURRENCY_MAKEFILE = """OBJ := build/a.o build/b.o build/c.o build/d.o

all: $(OBJ)

build:
\tmkdir -p $@

build/%.o: %.cpp | build
\t@echo "START $@" >> concurrency.log; sleep 1; g++ -std=c++17 -c $< -o $@; echo "END $@" >> concurrency.log

$(OBJ): | build
"""


def concurrency_fixture() -> int:
    """Build four independent objects with four job slots and report the highest
    number that were in flight at once, from markers the recipes write."""
    root = pathlib.Path(tempfile.mkdtemp(prefix="mqsim-dirorder-conc-"))
    try:
        for name in "abcd":
            (root / f"{name}.cpp").write_text(f"int value_{name}() {{ return 1; }}\n")
        (root / "Makefile").write_text(CONCURRENCY_MAKEFILE)
        result = subprocess.run(["make", "-j4"], cwd=root, capture_output=True, text=True)
        if result.returncode != 0:
            return -1
        log = (root / "concurrency.log").read_text().splitlines()
        open_now = high = 0
        for line in log:
            if line.startswith("START"):
                open_now += 1
                high = max(high, open_now)
            elif line.startswith("END"):
                open_now -= 1
        return high
    finally:
        subprocess.run(["rm", "-rf", str(root)])


def main() -> int:
    print("A. CLEAN PARALLEL BUILD")
    with BuildTree() as tree:
        check(not (tree.root / "build").exists(), "the copied tree has no build directory")
        built = tree.make(f"-j{max(8, jobs())}")
        check(built.returncode == 0, f"make -j{max(8, jobs())} from nothing succeeds")
        check(len(tree.objects()) > 0 and (tree.root / "MQSim").exists(),
              f"it produced {len(tree.objects())} objects and linked the binary")

        print("\nB. ORDERING")
        db = database(tree.root)
        build_dirs = set(order_only(rule_line(db, NESTED_OBJECT)))
        check(build_dirs,
              f"{NESTED_OBJECT} carries order-only prerequisites ({len(build_dirs)} of them)")
        check(str(pathlib.Path(NESTED_OBJECT).parent) in build_dirs,
              f"including {pathlib.Path(NESTED_OBJECT).parent}, the directory it is written into")

        objects = sorted(tree.objects())
        without = [o for o in objects if not order_only(rule_line(db, o))]
        check(not without,
              f"all {len(objects)} objects carry them, not only the ones whose pattern rule matched")
        for o in without[:5]:
            print(f"        without an order-only prerequisite: {o}")

        print("\nB (differential). ONE OBJECT TARGET ON A BARE TREE")
        tree.make("clean")
        here = tree.make(NESTED_OBJECT)
        check(here.returncode == 0 and (tree.root / NESTED_OBJECT).exists(),
              f"`make {NESTED_OBJECT}` with no build directory succeeds")

    with BuildTree() as control:
        had_edge = without_order_edge(control.root / "Makefile")
        check(had_edge, f"the Makefile under test contains the ordering edge `{ORDER_EDGE}`")
        db = database(control.root)
        check(not order_only(rule_line(db, f"{NESTED_OBJECT}")),
              "the previous graph gave that object no order-only prerequisite")
        before = control.make(NESTED_OBJECT)
        check(before.returncode != 0,
              "and `make <object>` fails against it, which is the defect with the timing removed")
        check("unable to open output file" in (before.stdout + before.stderr),
              "the failure is the compiler being unable to write into a directory that does not exist")

    print("\nB (under load). A DELIBERATELY SLOW DIRECTORY RULE")
    with BuildTree() as slow:
        check(slow_the_directory_rule(slow.root / "Makefile"),
              "the directory rule is in the shape this case instruments")
        # More job slots than there are directories, so nothing but the ordering
        # edge can keep a compile from starting while the mkdirs sleep.
        result = slow.make("-j32")
        check(result.returncode == 0, "the build still succeeds with each mkdir taking a second")
        check("unable to open output file" not in (result.stdout + result.stderr),
              "no compile tried to write into a directory that did not exist yet")
        lines = (result.stdout + result.stderr).splitlines()
        mkdirs = [i for i, l in enumerate(lines) if l.startswith("sleep 1 && mkdir")]
        compiles = [i for i, l in enumerate(lines) if l.startswith("g++") and " -c " in l]
        if check(bool(mkdirs) and bool(compiles),
                 f"make reported {len(mkdirs)} directory creations and {len(compiles)} compiles"):
            check(max(mkdirs) < min(compiles),
                  "every directory creation was reported before the first compile")

    print("\nC. PARALLELISM PRESERVED")
    with BuildTree() as tree:
        tree.build()
        db = database(tree.root)
        objects = set(tree.objects())
        serialised = []
        for o in sorted(objects):
            line = rule_line(db, o)
            ordinary = line.split(":", 1)[1].split("|")[0].split() if ":" in line else []
            if objects & set(ordinary):
                serialised.append(o)
        check(not serialised,
              "no object is an ordinary prerequisite of another, so the compiles are independent")
        dirs_as_ordinary = []
        for o in sorted(objects):
            line = rule_line(db, o)
            ordinary = line.split(":", 1)[1].split("|")[0].split() if ":" in line else []
            if any(p.startswith("build/") or p == "build" for p in ordinary):
                dirs_as_ordinary.append(o)
        check(not dirs_as_ordinary,
              "and the directories appear only as order-only prerequisites, so they impose "
              "no rebuild and no serialisation once they exist")

        high = concurrency_fixture()
        check(high >= 2,
              f"in a fixture with the same ordering shape, {high} compiles ran at once")

        print("\nD. TOUCHING THE BUILD DIRECTORIES REBUILDS NOTHING")
        tree.normalise_times()
        before = tree.artifacts()
        for d in sorted((tree.root / "build").rglob("*")):
            if d.is_dir():
                os.utime(d, None)
        os.utime(tree.root / "build", None)
        after_touch = tree.build()
        check(after_touch.returncode == 0, "make after touching them succeeds")
        check(not tree.compiled_units(after_touch), "it compiles nothing")
        check(tree.recompiled(before, tree.artifacts()) == set(), "no object's timestamp moved")

        print("\nE. NO-OP BUILD")
        before = tree.artifacts()
        noop = tree.build()
        check(noop.returncode == 0 and not tree.compiled_units(noop),
              "a second make with no source change compiles nothing")
        check(tree.recompiled(before, tree.artifacts()) == set(), "and moves no timestamp")

        print("\nF. CLEAN")
        cleaned = tree.make("clean")
        check(cleaned.returncode == 0, "make clean succeeds")
        check(not tree.objects() and not tree.dep_files(),
              "no objects and no dependency files remain")
        check(not (tree.root / "build").exists() and not (tree.root / "MQSim").exists(),
              "the build tree and the binary are gone")

    if failures:
        print(f"\nRESULT: FAIL ({len(failures)} of the checks above)")
        return 1
    print("\nRESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
