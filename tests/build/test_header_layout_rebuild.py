#!/usr/bin/env python3
"""A class layout change must reach every translation unit that uses the class.

This is the severe form of the missed-rebuild defect, and the one that actually
cost time during stabilization.  A missed rebuild after an ordinary header edit
gives you an object built from older but self-consistent source.  A missed
rebuild after a *definition* change gives you a binary in which two objects
disagree about the layout of the same class: one was compiled when the class had
n members, the other when it had n+1.  Nothing fails to link, because the mangled
names did not change.  Every access through the stale object reads at the wrong
offset, so the symptom is a field that is correct in one code path and garbage in
another, or a `free(): invalid pointer` at construction - which reads as a memory
bug in the simulator rather than as a stale build.

The test has two halves, because there are two things worth proving.

  1. THE HAZARD IS REAL, AND DEPENDENCY TRACKING IS WHAT PREVENTS IT.
     A three-file fixture is built twice with the same compiler: once with a
     Makefile written the way this repository's was before the fix, and once the
     way it is now.  The fixture reports `sizeof` of one struct from two
     different translation units.  The struct then gains a member, one .cpp is
     edited as well - which is what a real change looks like - and each build is
     brought up to date.  Without dependency tracking the resulting binary prints
     two different sizes: the two layouts are demonstrated, not argued.  With it,
     one size.

  2. IT APPLIES TO THIS REPOSITORY'S HEADERS AND MAKEFILE.
     A real class in a real header gains a member, in a temporary copy of the
     tree, and every object the compiler says depends on that header must be
     recompiled - and the objects and the binary must actually change, so it is
     not a timestamp-only rebuild.  The copy is discarded; no production class is
     mutated.

Run:  python3 tests/build/test_header_layout_rebuild.py
"""
from __future__ import annotations

import os
import pathlib
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from buildprobe import (ARTIFACT_STAMP, EDIT_STAMP, SOURCE_STAMP,  # noqa: E402
                        BuildTree, dependents)

# A real class in a real header, with dependents that reach it both directly and
# through another header.
HEADER = "src/ssd/SSDDevice.h"
# A line inside the class's private section; the probe member goes after it.
ANCHOR = "\tunsigned int _chipsPerChannel;"
PROBE_MEMBER = "\n\t// layout-change regression test probe member\n\tunsigned int layout_probe_ = 0;\n"

failures: list[str] = []


def check(condition: bool, what: str) -> bool:
    print(f"  {'PASS' if condition else 'FAIL'}  {what}")
    if not condition:
        failures.append(what)
    return bool(condition)


# --------------------------------------------------------------------------
# 1. The hazard, in a fixture
# --------------------------------------------------------------------------

FIXTURE_HEADER_BEFORE = "struct Shape { int a; };\n"
FIXTURE_HEADER_AFTER = "struct Shape { int a; long b; long c; };\n"

FIXTURE_A = '#include "shape.h"\nunsigned long size_seen_by_a() { return sizeof(Shape); }\n'
FIXTURE_B = '#include "shape.h"\nunsigned long size_seen_by_b() { return sizeof(Shape); }\n'
FIXTURE_MAIN = """#include <cstdio>
unsigned long size_seen_by_a();
unsigned long size_seen_by_b();
int main() { printf("%lu %lu\\n", size_seen_by_a(), size_seen_by_b()); }
"""

# Deliberately the same shape as the repository Makefile: a pattern rule, an
# object list, and - in the tracking variant only - -MMD -MP plus -include.
FIXTURE_MAKEFILE = """CXXFLAGS += -std=c++17 {depflags}
OBJ := build/probe_a.o build/probe_b.o build/main.o
DEP := $(OBJ:.o=.d)

all: build fixture

fixture: $(OBJ)
\tg++ $^ -o $@

build:
\tmkdir -p build

build/%.o: %.cpp
\tg++ $(CXXFLAGS) -c $< -o $@

clean:
\trm -rf build fixture

{include_line}
"""


def fixture_variant(tracking: bool) -> tuple[str, bool]:
    """Build the fixture, change the struct and one .cpp, rebuild, and return
    what the binary prints plus whether the build worked."""
    root = pathlib.Path(tempfile.mkdtemp(prefix="mqsim-layout-fixture-"))
    try:
        (root / "shape.h").write_text(FIXTURE_HEADER_BEFORE)
        (root / "probe_a.cpp").write_text(FIXTURE_A)
        (root / "probe_b.cpp").write_text(FIXTURE_B)
        (root / "main.cpp").write_text(FIXTURE_MAIN)
        (root / "Makefile").write_text(FIXTURE_MAKEFILE.format(
            depflags="-MMD -MP" if tracking else "",
            include_line="-include $(DEP)" if tracking else ""))

        first = subprocess.run(["make"], cwd=root, capture_output=True, text=True)
        if first.returncode != 0:
            return first.stdout + first.stderr, False

        for p in root.iterdir():
            if p.is_file():
                os.utime(p, (SOURCE_STAMP, SOURCE_STAMP))
        for p in (root / "build").rglob("*"):
            os.utime(p, (ARTIFACT_STAMP, ARTIFACT_STAMP))
        os.utime(root / "fixture", (ARTIFACT_STAMP, ARTIFACT_STAMP))

        # The struct grows, and the .cpp that motivated the change is edited too
        # - which is what makes the stale binary *mixed* rather than simply old.
        (root / "shape.h").write_text(FIXTURE_HEADER_AFTER)
        os.utime(root / "shape.h", (EDIT_STAMP, EDIT_STAMP))
        (root / "probe_a.cpp").write_text(FIXTURE_A + "// touched by the same change\n")
        os.utime(root / "probe_a.cpp", (EDIT_STAMP, EDIT_STAMP))

        second = subprocess.run(["make"], cwd=root, capture_output=True, text=True)
        if second.returncode != 0:
            return second.stdout + second.stderr, False
        run = subprocess.run(["./fixture"], cwd=root, capture_output=True, text=True)
        return run.stdout.strip(), True
    finally:
        subprocess.run(["rm", "-rf", str(root)])


def part_one() -> None:
    print("1. THE HAZARD, IN A FIXTURE")
    stale, ok_stale = fixture_variant(tracking=False)
    check(ok_stale, "the fixture builds without dependency tracking")
    sizes = stale.split()
    if check(len(sizes) == 2, f"the fixture reports two sizes (printed {stale!r})"):
        check(sizes[0] != sizes[1],
              "without dependency tracking one binary holds two layouts of the same "
              f"struct: sizeof is {sizes[0]} in one translation unit and {sizes[1]} in the other")

    tracked, ok_tracked = fixture_variant(tracking=True)
    check(ok_tracked, "the fixture builds with -MMD -MP and -include")
    sizes = tracked.split()
    if check(len(sizes) == 2, f"it reports two sizes (printed {tracked!r})"):
        check(sizes[0] == sizes[1],
              f"with dependency tracking both translation units agree: sizeof is {sizes[0]}")
        check(sizes[0] == "24",
              "and it is the size of the changed definition, so the stale object was "
              f"rebuilt rather than kept (got {sizes[0]}, expected 24)")


# --------------------------------------------------------------------------
# 2. The same guarantee, on this repository's headers
# --------------------------------------------------------------------------

def part_two() -> None:
    print(f"\n2. A REAL CLASS DEFINITION CHANGES ({HEADER})")
    with BuildTree() as tree:
        header = tree.root / HEADER
        original = header.read_text()
        if not check(ANCHOR in original,
                     f"the probe anchor is still present in {HEADER}"):
            return

        expect = dependents(HEADER, tree.root)
        print(f"    {len(expect)} dependent translation units per g++ -MM: "
              f"{sum(1 for v in expect.values() if v == 'direct')} direct, "
              f"{sum(1 for v in expect.values() if v == 'transitive')} transitive")
        expected_objects = {tree.object_of(tu) for tu in expect}

        first = tree.build()
        if not check(first.returncode == 0, "the copied tree builds"):
            print((first.stdout + first.stderr)[-2000:])
            return
        tree.normalise_times()
        before = tree.artifacts()

        # sizeof changes, so every object that lays out this class is now wrong.
        header.write_text(original.replace(ANCHOR, ANCHOR + PROBE_MEMBER, 1))
        os.utime(header, (EDIT_STAMP, EDIT_STAMP))

        result = tree.build()
        check(result.returncode == 0, "the incremental build after the change succeeds")
        after = tree.artifacts()
        recompiled = tree.recompiled(before, after)

        missing = expected_objects - recompiled
        check(not missing,
              "every translation unit that depends on the changed definition was recompiled")
        for m in sorted(missing):
            print(f"        missing: {m}")
        check(not (recompiled - expected_objects), "nothing else was recompiled")

        changed = {k for k in expected_objects
                   if k in before and before[k]["sha256"] != after[k]["sha256"]}
        check(len(changed) > 0,
              f"the recompiled objects really differ, so the new layout is in them "
              f"({len(changed)} of {len(expected_objects)} changed byte-for-byte)")
        check(before.get("MQSim", {}).get("sha256") != after.get("MQSim", {}).get("sha256"),
              "the relinked binary differs from the one built before the change")

        # Back to the original definition, and the tree must settle.
        header.write_text(original)
        os.utime(header, (EDIT_STAMP + 1000, EDIT_STAMP + 1000))
        restored = tree.build()
        check(restored.returncode == 0, "restoring the definition rebuilds cleanly")
        settled = tree.make("-q")
        check(settled.returncode == 0, "and the tree is then up to date")


def main() -> int:
    part_one()
    part_two()
    if failures:
        print(f"\nRESULT: FAIL ({len(failures)} of the checks above)")
        return 1
    print("\nRESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
