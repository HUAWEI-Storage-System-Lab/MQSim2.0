#!/usr/bin/env python3
"""The build must recompile a translation unit when a header it includes changes.

Without header dependencies `make` recompiles an object only when its own .cpp is
newer, so editing a header leaves every other translation unit holding the
previous definition.  Nothing fails to link and nothing warns.  If the edit
changed a class layout, the binary ends up containing two layouts of the same
class, and a field reads correctly in the one object that happened to be
recompiled and holds garbage in the rest.  This has already produced MQSim
binaries whose behaviour belonged to no revision of the source: a newly added
string member of an I/O flow parameter set arrived for only the last flow of a
workload, which read as a configuration-parser fault and was not one.

So this is a correctness test, not build hygiene.  What it asserts:

  A. DIRECT      changing a header a .cpp includes itself recompiles that object
  B. TRANSITIVE  changing a header reached only through another header recompiles
                 the ultimate dependent
  C. UNRELATED   objects that do not depend on the header are left alone
  D. FIRST BUILD a build from nothing works when no dependency file exists yet,
                 and produces one dependency file per object
  E. CLEAN       `make clean` removes objects, dependency files and the binary
  F. SECOND      a no-change `make` recompiles nothing
  G. DELETION    deleting a header that a recorded dependency still names does
                 not leave make refusing to run
  H. OVERRIDE    a command-line `make CXXFLAGS=...`, which replaces the flags
                 this Makefile sets, does not silently turn tracking off

The expected answer for A, B and C comes from `g++ -MM`, computed separately from
the dependency files the build writes, so the build is never asked to confirm its
own opinion.  Everything runs in a temporary copy of `src/` plus the
repository's own Makefile: the Makefile under test is the real one, while the
repository and the developer's build tree are untouched.  See buildprobe.py for
why timestamps are normalised — /usr/bin/make here is GNU Make 3.81, which
compares them at whole-second resolution.

One full build of the copy is needed (the D case); the whole test takes about
twenty seconds on a ten-core machine.

Run:  python3 tests/build/test_header_dependency_tracking.py
"""
from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from buildprobe import BuildTree, dependents  # noqa: E402

# A header a .cpp includes directly, with dependents beyond that one .cpp.
DIRECT_HEADER = "src/ssd/SSDDevice.h"

# A header no .cpp includes directly except its own: every other dependent
# reaches it through another header.  SSDDevice.h includes it, and
# src/ssd/SSDDevice.cpp does not, which is the two-hop case.
TRANSITIVE_HEADER = "src/storage_subsystem/StorageSubsystem.h"

MARKER = "\n// header-dependency regression test marker\n"

failures: list[str] = []


def check(condition: bool, what: str) -> bool:
    print(f"  {'PASS' if condition else 'FAIL'}  {what}")
    if not condition:
        failures.append(what)
    return bool(condition)


def report_set(label: str, items) -> None:
    for item in sorted(items):
        print(f"        {label} {item}")


def case_header_change(tree: BuildTree, header: str, label: str,
                       require_transitive: bool) -> None:
    """Edit one header, build, and demand exactly the objects the compiler says
    depend on it - no fewer, and no others."""
    expect = dependents(header, tree.root)
    kinds = sorted(set(expect.values()))
    print(f"    {len(expect)} dependent translation units per g++ -MM ({', '.join(kinds)})")
    if require_transitive:
        check(any(k == "transitive" for k in expect.values()),
              f"{label}: at least one dependent reaches {pathlib.Path(header).name} "
              "only through another header")

    expected_objects = {tree.object_of(tu) for tu in expect}
    original = (tree.root / header).read_text()
    before = tree.artifacts()

    tree.append_to_header(header, MARKER)
    result = tree.build()
    check(result.returncode == 0, f"{label}: the incremental build succeeds")

    recompiled = tree.recompiled(before, tree.artifacts())
    missing = expected_objects - recompiled
    extra = recompiled - expected_objects
    check(not missing, f"{label}: every dependent object was recompiled")
    report_set("missing:", missing)
    check(not extra, f"{label}: nothing else was recompiled")
    report_set("unexpected:", extra)

    # C, stated as a named object rather than only as an empty set.
    untouched = tree.objects() - expected_objects
    if untouched:
        example = sorted(untouched)[0]
        check(example not in recompiled,
              f"{label}: {example}, which does not depend on the header, did not recompile "
              f"({len(untouched)} such objects)")

    # The compiled-command evidence, independent of timestamps.
    compiled = tree.compiled_units(result)
    check(compiled == set(expect),
          f"{label}: make's own compile commands name exactly the dependent .cpp files")

    # Put the header back and return the tree to a consistent built state.
    (tree.root / header).write_text(original)
    tree.build()
    tree.normalise_times()


def main() -> int:
    with BuildTree() as tree:
        print("D. FIRST BUILD (no dependency file exists yet)")
        check(not tree.dep_files(), "the copied tree starts with no dependency files")
        first = tree.build()
        check(first.returncode == 0, "a build from nothing succeeds")
        objects, deps = tree.objects(), tree.dep_files()
        check(len(objects) > 0 and len(deps) > 0,
              f"the build produced {len(objects)} objects and {len(deps)} dependency files")
        expected_deps = {o[:-2] + ".d" for o in objects}
        check(expected_deps == deps, "every object has its own dependency file")
        check((tree.root / "MQSim").exists(), "the binary was linked")
        # Guarded rather than indexed: with a Makefile that emits no dependency
        # files at all this must record two more failures and carry on to the
        # cases that matter, not stop the run with a traceback.
        if deps:
            some_dep = sorted(deps)[0]
            text = (tree.root / some_dep).read_text()
            check(".h" in text, f"{some_dep} names the headers its object depends on")
            check(" /usr/include" not in text and " /Library" not in text,
                  f"{some_dep} lists project headers only, not system ones (-MMD, not -MD)")
        else:
            check(False, "a dependency file exists to inspect")
        tree.normalise_times()

        print("\nF. SECOND BUILD (no change)")
        before = tree.artifacts()
        noop = tree.build()
        check(noop.returncode == 0, "a no-change build succeeds")
        check(not tree.compiled_units(noop), "it compiles nothing")
        check(tree.recompiled(before, tree.artifacts()) == set(),
              "no object's timestamp moved")

        print(f"\nA. DIRECT DEPENDENCY ({DIRECT_HEADER})")
        case_header_change(tree, DIRECT_HEADER, "A", require_transitive=False)

        print(f"\nB. TRANSITIVE DEPENDENCY ({TRANSITIVE_HEADER})")
        case_header_change(tree, TRANSITIVE_HEADER, "B", require_transitive=True)

        print("\nG. A DELETED HEADER DOES NOT WEDGE MAKE")
        probe = "src/ssd/dep_probe_only_for_this_test.h"
        host = tree.root / "src/ssd/Stats.cpp"
        host_original = host.read_text()
        (tree.root / probe).write_text("// deleted again below\n")
        host.write_text(f'#include "{pathlib.Path(probe).name}"\n' + host_original)
        tree.normalise_times()
        tree.touch_header("src/ssd/Stats.cpp")
        built = tree.build()
        stats_dep = tree.root / "build/ssd/Stats.d"
        recorded = stats_dep.read_text() if stats_dep.exists() else ""
        check(built.returncode == 0 and pathlib.Path(probe).name in recorded,
              "a dependency file records the new header")
        (tree.root / probe).unlink()
        host.write_text(host_original)
        tree.touch_header("src/ssd/Stats.cpp")
        after_delete = tree.build()
        check(after_delete.returncode == 0,
              "the build still runs after that header is deleted and its include removed")
        check("No rule to make target" not in (after_delete.stdout + after_delete.stderr),
              "make does not report a missing prerequisite for the deleted header")

        print("\nE. CLEAN")
        cleaned = tree.make("clean")
        check(cleaned.returncode == 0, "make clean succeeds")
        check(not tree.objects(), "no object files remain")
        check(not tree.dep_files(), "no dependency files remain")
        check(not (tree.root / "MQSim").exists(), "the binary is gone")
        check(not (tree.root / "build").exists(), "the build tree is gone")

        print("\nH. A COMMAND-LINE CXXFLAGS DOES NOT TURN TRACKING OFF")
        # A variable assigned on the command line replaces the one this Makefile
        # sets, so dependency flags carried in CXXFLAGS would vanish for exactly
        # the one-off builds whose results get trusted - a sanitizer run, an -O2
        # run.  One object is enough to state it, so this case is cheap.
        override = ["CXXFLAGS=-std=c++17 -w"]
        one = tree.make("build/ssd/Stats.o", *override)
        check(one.returncode == 0, "an object builds with CXXFLAGS given on the command line")
        check((tree.root / "build/ssd/Stats.d").exists(),
              "its dependency file was still written")

    if failures:
        print(f"\nRESULT: FAIL ({len(failures)} of the checks above)")
        return 1
    print("\nRESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
