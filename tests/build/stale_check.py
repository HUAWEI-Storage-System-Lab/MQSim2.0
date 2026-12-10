#!/usr/bin/env python3
"""Detect objects that `make` will wrongly consider up to date.

WHY THIS EXISTS.  The dependency tracking in this tree is correct: editing a
header recompiles exactly the translation units whose `.d` file names it — 29 of
97 for `src/ssd/Stats.h`, matching the recorded closure exactly.  What is *not*
reliable is the comparison make uses to decide.

macOS ships **GNU Make 3.81**, which compares modification times at one-second
granularity and treats "not older than" as up to date.  Any operation that
rewrites a working-tree file's mtime without the developer editing it — `git
stash push`/`pop`, `checkout`, `rebase`, `merge` — can land that file in the same
second as the objects built moments earlier.  Make then skips those objects and
reports nothing to do, leaving a binary assembled from two different versions of
a header.

That is not hypothetical.  It was reproduced during Stage 6B.0: a probe member
added to `DeviceStats`, built (29 objects), stashed, rebuilt (**21**), popped,
rebuilt (**16**) — and the resulting binary differed from a clean build of the
identical source.  The same mechanism produced the segfaulting binary in Stage
5G/F12 and the stale instrumented binary in F11.

WHAT THIS CHECKS.  For every object, every prerequisite listed in its `.d` file
must be **strictly older** than the object.  A prerequisite with an equal or
newer timestamp is exactly the case make cannot see.

    tests/build/stale_check.py            # check ./build
    tests/build/stale_check.py --quiet    # exit status only

Exit 0 when the tree is trustworthy, 1 when it is not.  A non-zero exit means
`make clean` before believing anything the binary tells you.
"""
from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent


def prerequisites(dep_file: Path):
    """The prerequisites a .d file names, one per returned path.

    A .d file is `target: a b c \\<newline> d e`.  Only the prerequisite side
    matters, and -MP adds bare phony targets for each header, which appear as
    lines ending in ':' with nothing after them; those are skipped.
    """
    text = dep_file.read_text(errors="replace").replace("\\\n", " ")
    out = []
    for line in text.splitlines():
        if ":" not in line:
            continue
        lhs, _, rhs = line.partition(":")
        if not rhs.strip():
            continue                      # a -MP phony target, not a rule
        for tok in rhs.split():
            if tok and not tok.endswith(":"):
                out.append(tok)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description="detect objects make cannot see as stale")
    ap.add_argument("--build-dir", default=str(REPO / "build"))
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()
    build = Path(a.build_dir)
    if not build.is_dir():
        if not a.quiet:
            print(f"  no build directory at {build} — nothing to check (a clean tree is trustworthy)")
        return 0

    objects = sorted(build.rglob("*.o"))
    if not objects:
        if not a.quiet:
            print("  no objects — nothing to check")
        return 0

    suspect, checked = [], 0
    for obj in objects:
        dep = obj.with_suffix(".d")
        if not dep.is_file():
            suspect.append((obj, None, "no dependency file — this object's inputs are unknown"))
            continue
        o_mtime = obj.stat().st_mtime
        for pre in prerequisites(dep):
            p = Path(pre)
            if not p.is_absolute():
                p = REPO / p
            try:
                p_mtime = p.stat().st_mtime
            except OSError:
                continue                  # a deleted header; -MP keeps make working
            checked += 1
            if p_mtime >= o_mtime:
                suspect.append((obj, p, f"prerequisite mtime {p_mtime:.0f} >= object {o_mtime:.0f}"))
                break

    if not a.quiet:
        print(f"  objects {len(objects)}, prerequisite comparisons {checked}")
    if suspect:
        print(f"  STALE: {len(suspect)} object(s) make would wrongly treat as current")
        for obj, pre, why in suspect[:12]:
            rel = obj.relative_to(REPO) if obj.is_relative_to(REPO) else obj
            print(f"    {rel}")
            print(f"      {why}")
            if pre is not None:
                p = pre.relative_to(REPO) if pre.is_relative_to(REPO) else pre
                print(f"      prerequisite: {p}")
        if len(suspect) > 12:
            print(f"    ... and {len(suspect) - 12} more")
        print("  -> run `make clean` before trusting this binary")
        return 1
    if not a.quiet:
        print("  OK — every object is strictly newer than all of its prerequisites")
    return 0


if __name__ == "__main__":
    sys.exit(main())
