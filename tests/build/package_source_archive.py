#!/usr/bin/env python3
"""Package a standalone, `.git`-free source distribution.

This is a BOUNDED provenance-qualification tool: it exists so the
project's own standalone-archive provenance work has a real archive to
build, extract and verify against, not a mocked one.

Packages exactly `git ls-files`'s own output -- the project's existing,
authoritative definition of "source" (nothing gitignored, nothing untracked,
with no separate inclusion/exclusion list invented here) -- plus a generated
SOURCE_MANIFEST.json at the archive root recording each tracked file's own
sha256 and the commit this was packaged from (the latter clearly namespaced
as `origin_commit`, a RECORDED claim, never conflated with a verified
identity -- see execution_record.py's own source_content_fingerprint).

No `.git` directory, working-tree metadata, or any other git artifact is
ever included.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent

MANIFEST_NAME = "SOURCE_MANIFEST.json"


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def tracked_files(repo: Path) -> list[str]:
    p = subprocess.run(["git", "-C", str(repo), "ls-files"],
                       capture_output=True, text=True, timeout=60, check=True)
    files = sorted(line for line in p.stdout.splitlines() if line)
    if not files:
        raise RuntimeError(f"`git ls-files` returned nothing from {repo} -- "
                           "not a git checkout, or an empty one")
    return files


def origin_commit(repo: Path) -> str:
    p = subprocess.run(["git", "-C", str(repo), "rev-parse", "HEAD"],
                       capture_output=True, text=True, timeout=30)
    return p.stdout.strip() if p.returncode == 0 else ""


def build_staging_dir(repo: Path, dest: Path) -> Path:
    """Copy exactly the tracked files into `dest`, plus SOURCE_MANIFEST.json.

    `dest` must not already exist (refuses to merge into or overwrite an
    unrelated directory's own contents).
    """
    if dest.exists():
        raise RuntimeError(f"{dest} already exists; refusing to stage into it")
    files = tracked_files(repo)
    dest.mkdir(parents=True)
    manifest = {"origin_commit": origin_commit(repo), "files": {}}
    for rel in files:
        src = repo / rel
        if not src.is_file():
            # A tracked symlink or submodule entry: this project has
            # neither at the time of writing (confirmed: `git ls-files -s`
            # shows only ordinary mode-100644/100755 blobs), so this is
            # refused loudly rather than silently skipped or mis-packaged.
            raise RuntimeError(f"{rel} is tracked but is not a regular file "
                               "(symlink or submodule?) -- not supported")
        dst = dest / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        manifest["files"][rel] = sha256_file(src)
    (dest / MANIFEST_NAME).write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    return dest


def build_tarball(repo: Path, out: Path) -> Path:
    """A `.tar.gz` of the same staged content, built via a temp staging dir."""
    import tempfile
    with tempfile.TemporaryDirectory(prefix="mqsim-source-stage-") as tmp:
        staged = build_staging_dir(repo, Path(tmp) / "stage")
        with tarfile.open(out, "w:gz") as tf:
            for p in sorted(staged.rglob("*")):
                if p.is_file():
                    tf.add(p, arcname=p.relative_to(staged))
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", default=str(REPO))
    ap.add_argument("--out", required=True,
                    help="output directory (staged, uncompressed) or .tar.gz path")
    args = ap.parse_args()
    repo = Path(args.repo).resolve()
    out = Path(args.out)
    if out.suffixes[-2:] == [".tar", ".gz"] or out.suffix == ".tgz":
        build_tarball(repo, out)
        print(f"wrote {out}")
    else:
        build_staging_dir(repo, out)
        print(f"staged into {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
