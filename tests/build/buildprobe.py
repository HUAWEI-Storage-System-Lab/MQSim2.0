#!/usr/bin/env python3
"""Shared machinery for the build-correctness tests in this directory.

Both tests here answer the same kind of question: after a header changes, which
objects does `make` actually recompile?  Three things make that question awkward
to ask reliably, and this module handles all three.

**It works on a copy of the tree, never on the repository.**  A test that edits
headers and runs `make clean` in the working copy would destroy the developer's
build state and risk leaving the tree dirty if it were interrupted.  Every case
runs in a temporary directory holding `src/` and the repository's own `Makefile`,
so the Makefile under test is the real one while nothing in the repository is
touched.  The copy is removed afterwards.

**It normalises timestamps.**  `/usr/bin/make` on macOS is GNU Make 3.81, which
compares modification times at whole-second resolution: a header written in the
same second as the object that depends on it is not seen as newer, and the
rebuild is silently skipped.  Real edits are seconds apart so this rarely bites a
person, but a test that builds and then immediately edits would be flaky.  After
each baseline build the helper stamps every source at one fixed old time and
every build artifact at a later one, then stamps an edited header later still, so
"newer" is unambiguous under any make version.

**It takes the expected answer from the compiler, not from the Makefile.**  The
set of translation units that depend on a header comes from `g++ -MM`, computed
independently of the dependency files the build generates.  A test that asked the
build what the build thinks would pass no matter what the build did.
"""
from __future__ import annotations

import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[2]

# Kept in step with MODULES in the repository Makefile; the include path the
# compiler needs to resolve the project's quoted includes.
MODULES = ("host host/IOFlows communication split_ftl nvm_chip nvm_chip/FlashMemory"
           " storage_subsystem sim ssd utils").split()

SOURCE_STAMP = 1_600_000_000          # every source file, after a baseline build
ARTIFACT_STAMP = SOURCE_STAMP + 1_000  # every object, .d and binary
EDIT_STAMP = ARTIFACT_STAMP + 1_000    # a header the test edits


def jobs() -> int:
    return max(1, (os.cpu_count() or 2) - 2)


class BuildTree:
    """A throwaway copy of the repository's buildable tree."""

    def __init__(self) -> None:
        self.root = pathlib.Path(tempfile.mkdtemp(prefix="mqsim-builddep-"))
        shutil.copytree(REPO / "src", self.root / "src")
        shutil.copy2(REPO / "Makefile", self.root / "Makefile")

    def close(self) -> None:
        shutil.rmtree(self.root, ignore_errors=True)

    def __enter__(self) -> "BuildTree":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    # -- make ---------------------------------------------------------------

    def make(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run(["make", *args], cwd=self.root,
                              capture_output=True, text=True)

    def build(self, *args: str) -> subprocess.CompletedProcess:
        return self.make(f"-j{jobs()}", *args)

    def compiled_units(self, result: subprocess.CompletedProcess) -> set[str]:
        """The .cpp files a make run actually compiled, read off its own command
        lines rather than inferred from timestamps."""
        return set(re.findall(r"-c (src/\S+\.cpp)", result.stdout + result.stderr))

    # -- artifacts ----------------------------------------------------------

    def artifacts(self) -> dict[str, dict]:
        out: dict[str, dict] = {}
        for pattern in ("*.o", "*.d"):
            for p in sorted((self.root / "build").rglob(pattern)):
                out[str(p.relative_to(self.root))] = {
                    "sha256": hashlib.sha256(p.read_bytes()).hexdigest(),
                    "mtime": p.stat().st_mtime,
                }
        binary = self.root / "MQSim"
        if binary.exists():
            out["MQSim"] = {"sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
                            "mtime": binary.stat().st_mtime}
        return out

    def objects(self) -> set[str]:
        return {k for k in self.artifacts() if k.endswith(".o")}

    def dep_files(self) -> set[str]:
        return {k for k in self.artifacts() if k.endswith(".d")}

    def normalise_times(self) -> None:
        """Sources old, artifacts newer, so that a later edit is unambiguously
        newer than every artifact even at whole-second resolution."""
        for p in (self.root / "src").rglob("*"):
            if p.is_file():
                os.utime(p, (SOURCE_STAMP, SOURCE_STAMP))
        for p in (self.root / "build").rglob("*"):
            if p.is_file():
                os.utime(p, (ARTIFACT_STAMP, ARTIFACT_STAMP))
        binary = self.root / "MQSim"
        if binary.exists():
            os.utime(binary, (ARTIFACT_STAMP, ARTIFACT_STAMP))

    # -- editing ------------------------------------------------------------

    def append_to_header(self, rel: str, text: str) -> None:
        """A real content change, stamped later than every artifact."""
        p = self.root / rel
        p.write_text(p.read_text() + text)
        os.utime(p, (EDIT_STAMP, EDIT_STAMP))

    def touch_header(self, rel: str) -> None:
        os.utime(self.root / rel, (EDIT_STAMP, EDIT_STAMP))

    def object_of(self, tu: str) -> str:
        return "build/" + tu[len("src/"):-len(".cpp")] + ".o"

    def recompiled(self, before: dict, after: dict) -> set[str]:
        return {k for k in after
                if k.endswith(".o") and (k not in before or before[k]["mtime"] != after[k]["mtime"])}


def dependents(header: str, root: pathlib.Path | None = None) -> dict[str, str]:
    """Translation units that depend on `header`, from the compiler.

    Returns {translation unit: "direct" | "transitive"}.  `direct` means the
    .cpp names the header itself; `transitive` means it arrives through another
    header, which is the case a dependency-free Makefile cannot possibly get
    right and the interesting half of this test.
    """
    base = root or REPO
    inc = [f"-I{base}/src/{m}" for m in MODULES] + [f"-I{base}/src"]
    target = (base / header).resolve()
    out: dict[str, str] = {}
    for module in MODULES + ["."]:
        for tu in sorted((base / "src" / module).glob("*.cpp")):
            mm = subprocess.run(["g++", "-std=c++17", *inc, "-MM", str(tu)],
                                capture_output=True, text=True, cwd=base)
            names = mm.stdout.replace("\\\n", " ")
            deps = set()
            for item in (names.split(":", 1)[1].split() if ":" in names else []):
                p = pathlib.Path(item)
                if not p.is_absolute():
                    p = base / p
                try:
                    deps.add(p.resolve())
                except OSError:
                    continue
            if target not in deps:
                continue
            rel = str(tu.relative_to(base))
            written = set()
            for line in tu.read_text(errors="replace").splitlines():
                m = re.match(r'\s*#\s*include\s*"([^"]+)"', line)
                if not m:
                    continue
                for cand in [tu.parent / m.group(1)] + [base/"src"/mod/m.group(1) for mod in MODULES]:
                    if cand.exists():
                        written.add(cand.resolve())
                        break
            out[rel] = "direct" if target in written else "transitive"
    return out
