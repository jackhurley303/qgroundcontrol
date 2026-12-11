#!/usr/bin/env python3
"""Cut a beta branch: a named commit's tree plus one commit generated from BetaSpec.

The branch is never edited by hand. A wrong beta branch means a wrong entry in
`beta_spec.py`; fix the entry and cut again. The tool never pushes.

Examples:
    ./tools/beta/make_beta_branch.py 5.2.0-beta.1 --from HEAD --check
    ./tools/beta/make_beta_branch.py 5.2.0-beta.1 --from plugin-infrastructure-with-qdrive

`--check` applies the spec to a temporary worktree, reports each entry, makes no branch and
leaves the caller's working tree and branches untouched.
"""

from __future__ import annotations

import argparse
import re
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

# Imported only for its side effect: it installs the CI error and debug hooks.
import _bootstrap as _bootstrap
import beta.beta_spec as beta_spec_module
from beta.beta_spec import BETA_SPEC, Copy, Entry, Replace
from common.file_traversal import find_repo_root
from common.git import run_git

VERSION_PATTERN = re.compile(r"^\d+\.\d+\.\d+-beta\.\d+$")


class BetaError(Exception):
    """A refusal or a failed entry. The message names the entry or the check."""


def _inside(root: Path, entry_id: str, relative: str) -> Path:
    """Return *relative* under *root*, refusing a path that a symlink sends outside the tree."""
    target = (root / relative).resolve()
    if not target.is_relative_to(root.resolve()):
        raise BetaError(f"{entry_id}: {relative} resolves outside the worktree")
    return target


def apply_entry(root: Path, entry: Entry) -> str:
    """Apply one entry to the tree at *root* and return a one-line report. Raise BetaError."""
    if isinstance(entry, Copy):
        src = _inside(root, entry.id, entry.src)
        dest = _inside(root, entry.id, entry.dest)
        if not src.is_file():
            raise BetaError(f"{entry.id}: copy source {entry.src} is not a file")
        data = src.read_bytes()
        if dest.is_file() and dest.read_bytes() == data:
            raise BetaError(f"{entry.id}: copy of {entry.src} does not change {entry.dest}")
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(data)
        return f"{entry.id}: {entry.dest} copied from {entry.src}"

    path = _inside(root, entry.id, entry.path)
    if not path.is_file():
        raise BetaError(f"{entry.id}: {entry.path} is not a file")
    before = path.read_bytes()
    found = before.count(entry.old)
    if found != entry.count:
        raise BetaError(
            f"{entry.id}: expected {entry.count} match(es) of the old text in {entry.path}, "
            f"found {found}"
        )
    after = before.replace(entry.old, entry.new)
    if after == before:
        raise BetaError(f"{entry.id}: {entry.path} did not change")
    path.write_bytes(after)
    return f"{entry.id}: {entry.path} ({entry.count} replacement{'s' * (entry.count != 1)})"


def apply_spec(root: Path, spec: tuple[Entry, ...] = BETA_SPEC) -> list[str]:
    """Apply every entry in order; return the report lines. Stop at the first failure."""
    ids = [entry.id for entry in spec]
    if len(set(ids)) != len(ids):
        raise BetaError("BetaSpec has a repeated entry id")
    return [apply_entry(root, entry) for entry in spec]


def entry_paths(spec: tuple[Entry, ...]) -> list[str]:
    """Every path an entry writes, once each, in spec order."""
    paths = [entry.path if isinstance(entry, Replace) else entry.dest for entry in spec]
    return list(dict.fromkeys(paths))


def _git(repo: Path, *args: str) -> str:
    result = run_git(*args, cwd=repo)
    if result.returncode != 0:
        raise BetaError(f"git {' '.join(args)} failed: {result.stderr.strip()}")
    return result.stdout.strip()


def cut(
    repo: Path,
    version: str,
    ref: str,
    *,
    check: bool,
    spec: tuple[Entry, ...] = BETA_SPEC,
    out=print,
) -> str:
    """Cut `beta/<version>` from *ref* in *repo*, or with *check* only prove the spec applies.

    Returns the new commit's SHA, or the base SHA with *check*. The work happens in a temporary
    worktree that is removed afterward, so *repo*'s working tree and HEAD never move.
    """
    if not VERSION_PATTERN.match(version):
        raise BetaError(f"version {version!r} is not <X.Y.Z>-beta.<N>")
    branch = f"beta/{version}"
    if _git(repo, "status", "--porcelain"):
        raise BetaError("the working tree is dirty; commit or stash first")
    if (
        run_git("rev-parse", "--verify", "--quiet", f"refs/heads/{branch}", cwd=repo).returncode
        == 0
    ):
        raise BetaError(f"branch {branch} already exists")
    probe = run_git("rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}", cwd=repo)
    if probe.returncode != 0:
        raise BetaError(f"--from ref {ref!r} does not exist")
    base = probe.stdout.strip()

    scratch = Path(tempfile.mkdtemp(prefix="beta-cut-"))
    tree = scratch / "tree"
    try:
        _git(repo, "worktree", "add", "--detach", str(tree), base)
        try:
            for line in apply_spec(tree, spec):
                out(f"  ok {line}")
            if check:
                out(f"check passed: {len(spec)} entries apply to {base[:12]}")
                return base
            spec_hash = _git(repo, "hash-object", beta_spec_module.__file__)[:12]
            _git(tree, "add", "--", *entry_paths(spec))
            # The commit is generated, so no hook runs on it. The branch is made only after the
            # commit succeeds; a failed commit leaves no ref behind to block the retry.
            _git(
                tree,
                "commit",
                "--no-verify",
                "-m",
                f"Generate {branch} from BetaSpec\n\nCut from {base}.\nBetaSpec revision {spec_hash}.",
            )
            sha = _git(tree, "rev-parse", "HEAD")
            _git(repo, "branch", branch, sha)
            out(f"cut {branch} at {sha[:12]} from {base[:12]}; push is yours")
            return sha
        finally:
            run_git("worktree", "remove", "--force", str(tree), cwd=repo)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
        run_git("worktree", "prune", cwd=repo)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Cut a beta branch from BetaSpec.")
    parser.add_argument("version", help="<X.Y.Z>-beta.<N>")
    parser.add_argument("--from", dest="ref", required=True, help="commit-ish to cut from")
    parser.add_argument("--check", action="store_true", help="apply to a temporary worktree only")
    args = parser.parse_args(argv)
    try:
        cut(find_repo_root(), args.version, args.ref, check=args.check)
    except BetaError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
