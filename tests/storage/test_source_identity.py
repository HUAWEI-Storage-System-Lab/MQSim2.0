#!/usr/bin/env python3
"""Source identity in a git checkout vs. a standalone source archive.

CONFIRMED ORIGINAL DEFECT: test_t9d_execution_provenance.py's own commit
check (`len(git_commit) == 40`) assumed a valid source identity is always a
40-character git commit hash. tests/common/execution_record.py's own
`git_commit()` returns "" whenever git cannot answer -- including, simply,
whenever there is no `.git` at all, which is exactly the normal state of any
extracted standalone source distribution. The SAME assumption is also
independently present in tests/kv/test_full_runner_execution.py and
tests/moe/test_runner_execution.py (T02, explicitly out of this task's own
scope -- see the report accompanying this work).

A SECOND, previously untested defect was found while building this coverage:
`git_commit()` (and so every one of its callers) did not check whether
`repo` itself held `.git` before asking git -- git's own discovery walks
UPWARD past a bare source tree with none of its own, so an archive extracted
INSIDE an unrelated git repository (a CI workspace, a user's own dotfiles
repo, ...) was silently attributed to that enclosing repository's own HEAD.
Scenario C below is the regression for that.

These are exercised with lightweight, disposable file-system fixtures --
`execution_record.py`'s own functions are called directly, with no simulator
execution needed for any of this (a real standalone-archive build and MQSim
run is covered separately, and reported on separately, in this task's own
evidence directory -- see the report's section J).
"""
from __future__ import annotations

import importlib.util
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent


def load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ex = load("execution_record", REPO / "tests" / "common" / "execution_record.py")


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def run(cmd, cwd=None):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=30)


def make_git_checkout(root: Path) -> Path:
    repo = root / "git_checkout"
    repo.mkdir(parents=True)
    run(["git", "init", "-q"], cwd=repo)
    run(["git", "config", "user.email", "test@example.invalid"], cwd=repo)
    run(["git", "config", "user.name", "Test"], cwd=repo)
    (repo / "src.txt").write_text("original\n")
    run(["git", "add", "src.txt"], cwd=repo)
    run(["git", "commit", "-q", "-m", "init"], cwd=repo)
    return repo


def make_manifest_archive(root: Path, name: str, files: dict, origin_commit: str = "a" * 40) -> Path:
    """A minimal standalone-archive fixture: `files` plus a matching manifest."""
    d = root / name
    d.mkdir(parents=True)
    manifest = {"origin_commit": origin_commit, "files": {}}
    for rel, content in files.items():
        p = d / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)
        manifest["files"][rel] = ex.sha256_file(p)
    (d / ex.SOURCE_MANIFEST_NAME).write_text(json.dumps(manifest))
    return d


def main() -> int:
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-source-identity-"))
    try:
        # =================================================== A. git checkout
        repo = make_git_checkout(root)
        clean = ex.source_identity(repo)
        r.check(clean["kind"] == "git" and len(clean["commit"]) == 40 and clean["dirty"] is False,
                "A: a clean checkout reports kind=git, a 40-char commit, and dirty=False",
                json.dumps(clean))

        (repo / "src.txt").write_text("modified\n")
        dirty = ex.source_identity(repo)
        r.check(dirty["kind"] == "git" and dirty["commit"] == clean["commit"] and dirty["dirty"] is True,
                "A: modifying a tracked source file keeps the same commit but flips dirty=True "
                "-- a modified working tree is never misrepresented as identical to its own "
                "clean commit",
                json.dumps(dirty))
        (repo / "src.txt").write_text("original\n")

        (repo / "untracked_new_file.txt").write_text("new\n")
        untracked_dirty = ex.source_identity(repo)
        r.check(untracked_dirty["dirty"] is True,
                "A: an untracked new file also counts as dirty -- it is a real difference "
                "from the committed tree, not something to silently ignore")
        (repo / "untracked_new_file.txt").unlink()

        bare = root / "no_git_no_manifest"
        bare.mkdir()
        (bare / "something.txt").write_text("x\n")
        unknown = ex.source_identity(bare)
        r.check(unknown == {"kind": "unknown"},
                "A: a bare directory with neither git metadata nor a manifest reports "
                "kind=unknown, never fabricating either a commit or a fingerprint",
                json.dumps(unknown))

        # ============================================ B. standalone archive
        files = {"a.txt": "alpha\n", "sub/b.txt": "beta\n"}
        archive = make_manifest_archive(root, "archive_valid", files)
        valid = ex.source_identity(archive)
        r.check(valid["kind"] == "content-fingerprint" and len(valid["fingerprint"]) == 64
                and valid["recorded_origin_commit"] == "a" * 40,
                "B: a valid archive with no .git reports kind=content-fingerprint, a verified "
                "64-char digest, and the manifest's own recorded (not verified-as-current) "
                "origin commit under its own clearly separate name",
                json.dumps(valid))

        extracted_1 = root / "extract_path_one"
        extracted_2 = root / "nested" / "deeper" / "extract_path_two"
        shutil.copytree(archive, extracted_1)
        shutil.copytree(archive, extracted_2)
        id_1 = ex.source_identity(extracted_1)
        id_2 = ex.source_identity(extracted_2)
        r.check(id_1 == id_2 and id_1["kind"] == "content-fingerprint",
                "B: the SAME archive content extracted to two different absolute paths "
                "(one nested several directories deep) produces an IDENTICAL source "
                "identity -- path-independent, as required",
                json.dumps([id_1, id_2]))

        modified = root / "archive_modified"
        shutil.copytree(archive, modified)
        (modified / "a.txt").write_text("TAMPERED\n")
        ex.invalidate_source_fingerprint_cache(modified)
        mismatch = ex.source_identity(modified)
        r.check(mismatch["kind"] == "content-fingerprint-mismatch" and "a.txt" in mismatch["problem"],
                "B: a manifest-listed file modified after extraction is DETECTED -- "
                "content-fingerprint-mismatch, not silently accepted and not conflated "
                "with 'no identity available at all'",
                json.dumps(mismatch))

        missing = root / "archive_missing_file"
        shutil.copytree(archive, missing)
        (missing / "sub" / "b.txt").unlink()
        ex.invalidate_source_fingerprint_cache(missing)
        missing_result = ex.source_identity(missing)
        r.check(missing_result["kind"] == "content-fingerprint-mismatch"
                and "b.txt" in missing_result["problem"],
                "B: a manifest-listed file deleted after extraction is DETECTED the same way",
                json.dumps(missing_result))

        bad_manifest = root / "archive_bad_manifest"
        bad_manifest.mkdir()
        (bad_manifest / ex.SOURCE_MANIFEST_NAME).write_text("{not valid json")
        bad_result = ex.source_identity(bad_manifest)
        r.check(bad_result["kind"] == "content-fingerprint-mismatch",
                "B: a present but unparseable/malformed manifest is reported as a mismatch, "
                "not silently treated as though no manifest were there at all",
                json.dumps(bad_result))

        no_manifest = root / "archive_no_manifest"
        no_manifest.mkdir()
        (no_manifest / "a.txt").write_text("alpha\n")
        no_manifest_result = ex.source_identity(no_manifest)
        r.check(no_manifest_result == {"kind": "unknown"},
                "B: a tree with no manifest at all (and no git) reports kind=unknown, "
                "distinct from a tree whose manifest actively disagrees with it",
                json.dumps(no_manifest_result))

        generated = root / "archive_with_generated_noise"
        shutil.copytree(archive, generated)
        (generated / "build").mkdir()
        (generated / "build" / "obj.o").write_bytes(b"\x00\x01")
        (generated / "run.log").write_text("some log output\n")
        (generated / "execution_record.json").write_text("{}")
        ex.invalidate_source_fingerprint_cache(generated)
        noisy = ex.source_identity(generated)
        r.check(noisy["kind"] == "content-fingerprint" and noisy["fingerprint"] == valid["fingerprint"],
                "B: unlisted generated artifacts (build/, a log file, this very process's own "
                "execution_record.json) sitting alongside the manifest's own files do not "
                "change the fingerprint at all -- they are not part of source identity",
                json.dumps(noisy))

        # ===================================== C. git discovery boundary
        enclosing = root / "enclosing_unrelated_repo"
        enclosing.mkdir()
        run(["git", "init", "-q"], cwd=enclosing)
        run(["git", "config", "user.email", "test@example.invalid"], cwd=enclosing)
        run(["git", "config", "user.name", "Test"], cwd=enclosing)
        (enclosing / "unrelated.txt").write_text("unrelated\n")
        run(["git", "add", "unrelated.txt"], cwd=enclosing)
        run(["git", "commit", "-q", "-m", "unrelated init"], cwd=enclosing)
        nested_archive = enclosing / "nested" / "mqsim_archive"
        nested_archive.parent.mkdir(parents=True)
        shutil.copytree(archive, nested_archive)

        nested_commit = ex.git_commit(nested_archive)
        r.check(nested_commit == "",
                "C: git_commit() on an archive with no .git of its own, nested inside an "
                "unrelated git repository, returns empty -- NOT the enclosing repository's "
                "own HEAD, which plain `git -C <dir> rev-parse HEAD` would have answered",
                repr(nested_commit))

        nested_identity = ex.source_identity(nested_archive)
        r.check(nested_identity["kind"] == "content-fingerprint"
                and nested_identity["fingerprint"] == valid["fingerprint"],
                "C: source_identity on the same nested archive correctly falls through to "
                "its own content fingerprint, never the enclosing repository's commit",
                json.dumps(nested_identity))
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 72)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail}")
    print("=" * 72)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
