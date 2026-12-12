"""Tests for tools/beta/make_beta_branch.py — the beta branch generator."""

from __future__ import annotations

import re
import subprocess
from typing import TYPE_CHECKING

import pytest
from beta.beta_spec import BETA_SPEC, Copy, Replace
from beta.make_beta_branch import BetaError, apply_entry, apply_spec, cut, entry_paths, main

from ._helpers import GIT_ENV, REPO_ROOT, commit_files, git

if TYPE_CHECKING:
    from pathlib import Path

VERSION = "1.2.3-beta.1"


def _spec() -> tuple:
    return (
        Replace("T1", "a.txt", b"alpha", b"ALPHA"),
        Replace("T2", "crlf.txt", b"two", b"TWO", count=2),
        Copy("T3", "a.txt", "copy.txt"),
    )


@pytest.fixture
def repo(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    # cut() runs git in this process, so pin identity and config the way the git() helper does.
    for key, value in GIT_ENV.items():
        monkeypatch.setenv(key, value)
    root = tmp_path / "repo"
    root.mkdir()
    git(root, "init", "-q")
    commit_files(root, {"a.txt": "alpha\nbeta\n"}, "base")
    (root / "crlf.txt").write_bytes(b"one two\r\ntwo three\r\n")
    git(root, "add", "-A")
    git(root, "commit", "-qm", "crlf")
    return root


def _silent(_line: str) -> None:
    return None


class TestApplyEntry:
    def test_replacement_keeps_crlf_endings(self, tmp_path: Path):
        (tmp_path / "f.txt").write_bytes(b"one two\r\ntwo three\r\n")
        apply_entry(tmp_path, Replace("T", "f.txt", b"two", b"TWO", count=2))
        assert (tmp_path / "f.txt").read_bytes() == b"one TWO\r\nTWO three\r\n"

    def test_absent_old_text_fails_and_names_entry(self, tmp_path: Path):
        (tmp_path / "f.txt").write_bytes(b"nothing here\n")
        with pytest.raises(BetaError, match=r"X9.*found 0"):
            apply_entry(tmp_path, Replace("X9", "f.txt", b"absent", b"x"))
        assert (tmp_path / "f.txt").read_bytes() == b"nothing here\n"

    def test_old_text_present_twice_fails(self, tmp_path: Path):
        (tmp_path / "f.txt").write_bytes(b"dup dup\n")
        with pytest.raises(BetaError, match=r"X8.*expected 1.*found 2"):
            apply_entry(tmp_path, Replace("X8", "f.txt", b"dup", b"x"))

    def test_wrong_stated_count_fails(self, tmp_path: Path):
        (tmp_path / "f.txt").write_bytes(b"dup dup\n")
        with pytest.raises(BetaError, match=r"expected 3.*found 2"):
            apply_entry(tmp_path, Replace("X7", "f.txt", b"dup", b"x", count=3))

    def test_missing_file_fails(self, tmp_path: Path):
        with pytest.raises(BetaError, match="X6"):
            apply_entry(tmp_path, Replace("X6", "nope.txt", b"a", b"b"))

    def test_entry_with_equal_old_and_new_is_rejected(self):
        with pytest.raises(ValueError, match="equals old"):
            Replace("X5", "f.txt", b"same", b"same")

    def test_path_outside_the_tree_is_rejected(self):
        with pytest.raises(ValueError, match="relative path"):
            Replace("X4", "../f.txt", b"a", b"b")
        with pytest.raises(ValueError, match="relative path"):
            Copy("X3", "/etc/hosts", "f.txt")

    def test_copy_that_changes_nothing_fails(self, tmp_path: Path):
        (tmp_path / "a.txt").write_bytes(b"same")
        (tmp_path / "b.txt").write_bytes(b"same")
        with pytest.raises(BetaError, match=r"X2.*does not change"):
            apply_entry(tmp_path, Copy("X2", "a.txt", "b.txt"))

    def test_copy_writes_bytes(self, tmp_path: Path):
        (tmp_path / "a.txt").write_bytes(b"x\r\ny")
        apply_entry(tmp_path, Copy("C", "a.txt", "sub/b.txt"))
        assert (tmp_path / "sub" / "b.txt").read_bytes() == b"x\r\ny"

    def test_repeated_entry_id_is_rejected(self, tmp_path: Path):
        (tmp_path / "f.txt").write_bytes(b"ab")
        spec = (Replace("D", "f.txt", b"a", b"x"), Replace("D", "f.txt", b"b", b"y"))
        with pytest.raises(BetaError, match="repeated"):
            apply_spec(tmp_path, spec)


class TestCut:
    def test_check_makes_no_branch_and_leaves_the_tree(self, repo: Path):
        head = git(repo, "rev-parse", "HEAD")
        cut(repo, VERSION, "HEAD", check=True, spec=_spec(), out=_silent)
        assert git(repo, "branch", "--list", "beta/*") == ""
        assert git(repo, "status", "--porcelain") == ""
        assert git(repo, "rev-parse", "HEAD") == head
        assert (repo / "a.txt").read_text() == "alpha\nbeta\n"
        assert git(repo, "worktree", "list").count("\n") == 0

    def test_check_failure_removes_the_worktree(self, repo: Path):
        bad = (Replace("B1", "a.txt", b"absent", b"x"),)
        with pytest.raises(BetaError, match="B1"):
            cut(repo, VERSION, "HEAD", check=True, spec=bad, out=_silent)
        assert git(repo, "worktree", "list").count("\n") == 0

    def test_cut_makes_one_commit_on_the_branch(self, repo: Path):
        base = git(repo, "rev-parse", "HEAD")
        sha = cut(repo, VERSION, "HEAD", check=False, spec=_spec(), out=_silent)
        branch = f"beta/{VERSION}"
        assert git(repo, "rev-parse", branch) == sha
        assert git(repo, "rev-parse", f"{branch}~1") == base
        assert git(repo, "show", f"{branch}:a.txt") == "ALPHA\nbeta"
        crlf = subprocess.run(
            ["git", "show", f"{branch}:crlf.txt"], cwd=repo, capture_output=True, check=True
        ).stdout
        assert crlf == b"one TWO\r\nTWO three\r\n"
        assert git(repo, "show", f"{branch}:copy.txt") == "ALPHA\nbeta"
        # The caller stays on its own branch with its own files.
        assert (repo / "a.txt").read_text() == "alpha\nbeta\n"
        assert git(repo, "rev-parse", "HEAD") == base
        assert git(repo, "worktree", "list").count("\n") == 0

    def test_cut_from_a_named_ref_other_than_head(self, repo: Path):
        first = git(repo, "rev-parse", "HEAD~1")
        # crlf.txt does not exist at the first commit, so the T2 entry fails there.
        with pytest.raises(BetaError, match="T2"):
            cut(repo, VERSION, first, check=True, spec=_spec(), out=_silent)

    def test_dirty_tree_is_refused(self, repo: Path):
        (repo / "a.txt").write_text("edited\n")
        with pytest.raises(BetaError, match="dirty"):
            cut(repo, VERSION, "HEAD", check=True, spec=_spec(), out=_silent)
        assert git(repo, "worktree", "list").count("\n") == 0

    def test_untracked_file_is_refused(self, repo: Path):
        (repo / "new.txt").write_text("x\n")
        with pytest.raises(BetaError, match="dirty"):
            cut(repo, VERSION, "HEAD", check=False, spec=_spec(), out=_silent)

    def test_existing_branch_is_refused(self, repo: Path):
        git(repo, "branch", f"beta/{VERSION}")
        with pytest.raises(BetaError, match="already exists"):
            cut(repo, VERSION, "HEAD", check=False, spec=_spec(), out=_silent)

    def test_existing_branch_is_refused_by_check_too(self, repo: Path):
        git(repo, "branch", f"beta/{VERSION}")
        with pytest.raises(BetaError, match="already exists"):
            cut(repo, VERSION, "HEAD", check=True, spec=_spec(), out=_silent)

    def test_failed_commit_leaves_no_branch(self, repo: Path, monkeypatch: pytest.MonkeyPatch):
        git(repo, "config", "user.useConfigOnly", "true")
        for key in (
            "GIT_AUTHOR_NAME",
            "GIT_AUTHOR_EMAIL",
            "GIT_COMMITTER_NAME",
            "GIT_COMMITTER_EMAIL",
        ):
            monkeypatch.delenv(key)
        with pytest.raises(BetaError, match="commit"):
            cut(repo, VERSION, "HEAD", check=False, spec=_spec(), out=_silent)
        assert git(repo, "branch", "--list", "beta/*") == ""
        assert git(repo, "worktree", "list").count("\n") == 0

    def test_failing_pre_commit_hook_does_not_block_the_cut(
        self, repo: Path, monkeypatch: pytest.MonkeyPatch
    ):
        hooks = repo.parent / "hooks"
        hooks.mkdir()
        (hooks / "pre-commit").write_text("#!/bin/sh\nexit 1\n")
        (hooks / "pre-commit").chmod(0o755)
        monkeypatch.setenv("GIT_CONFIG_VALUE_2", str(hooks))
        # Positive control: a plain commit in this environment does run the hook and fails.
        (repo / "x.txt").write_text("x\n")
        git_add = subprocess.run(["git", "add", "x.txt"], cwd=repo, check=True)
        assert git_add.returncode == 0
        plain = subprocess.run(["git", "commit", "-qm", "x"], cwd=repo, capture_output=True)
        assert plain.returncode != 0
        git(repo, "reset", "-q", "--hard")
        sha = cut(repo, VERSION, "HEAD", check=False, spec=_spec(), out=_silent)
        assert git(repo, "rev-parse", f"beta/{VERSION}") == sha

    def test_commit_message_names_the_spec_revision(self, repo: Path):
        cut(repo, VERSION, "HEAD", check=False, spec=_spec(), out=_silent)
        message = git(repo, "log", "-1", "--format=%B", f"beta/{VERSION}")
        assert "BetaSpec revision " in message
        assert f"Cut from {git(repo, 'rev-parse', 'HEAD')}" in message

    def test_symlink_out_of_the_tree_is_refused(self, tmp_path: Path):
        outside = tmp_path / "outside"
        outside.mkdir()
        (outside / "f.txt").write_bytes(b"keep")
        tree = tmp_path / "tree"
        tree.mkdir()
        (tree / "link").symlink_to(outside)
        with pytest.raises(BetaError, match=r"S1.*outside the worktree"):
            apply_entry(tree, Replace("S1", "link/f.txt", b"keep", b"gone"))
        assert (outside / "f.txt").read_bytes() == b"keep"
        with pytest.raises(BetaError, match=r"S2.*outside the worktree"):
            apply_entry(tree, Copy("S2", "link/f.txt", "link/g.txt"))
        assert not (outside / "g.txt").exists()

    def test_missing_from_ref_is_refused(self, repo: Path):
        with pytest.raises(BetaError, match="does not exist"):
            cut(repo, VERSION, "no-such-ref", check=True, spec=_spec(), out=_silent)

    def test_bad_version_is_refused(self, repo: Path):
        with pytest.raises(BetaError, match=re.escape("not <X.Y.Z>-beta.<N>")):
            cut(repo, "5.2.0", "HEAD", check=True, spec=_spec(), out=_silent)

    def test_from_is_required(self, capsys: pytest.CaptureFixture[str]):
        with pytest.raises(SystemExit) as exit_info:
            main([VERSION, "--check"])
        assert exit_info.value.code == 2
        assert "--from" in capsys.readouterr().err

    def test_never_pushes(self, repo: Path, tmp_path: Path):
        remote = tmp_path / "remote.git"
        subprocess.run(["git", "init", "-q", "--bare", str(remote)], check=True)
        git(repo, "remote", "add", "origin", str(remote))
        cut(repo, VERSION, "HEAD", check=False, spec=_spec(), out=_silent)
        assert git(remote, "branch", "--list") == ""


class TestBetaSpec:
    def test_entry_ids_are_unique(self):
        ids = [entry.id for entry in BETA_SPEC]
        assert len(ids) == len(set(ids))

    def test_s1_entries_are_present(self):
        wanted = {"I1", "I2", "I3", "W1", "W2", "W3", "W4", "W5", "W6", "W7", "W8"}
        wanted |= {"M1a", "M1b", "M1c", "M2", "M3", "A1", "A2", "A3", "R1", "K1", "K2"}
        wanted |= {"W9", "W10", "W11", "W12"}
        assert wanted == {entry.id for entry in BETA_SPEC}

    def test_w5_states_its_count_of_nine(self):
        w5 = next(entry for entry in BETA_SPEC if entry.id == "W5")
        assert isinstance(w5, Replace)
        assert w5.count == 9

    def test_every_entry_applies_to_the_mainline_files_at_head(self, tmp_path: Path):
        """Each entry's old text matches HEAD's file bytes, with the stated count."""
        for path in entry_paths(BETA_SPEC):
            blob = subprocess.run(
                ["git", "show", f"HEAD:{path}"], cwd=REPO_ROOT, capture_output=True, check=True
            ).stdout
            target = tmp_path / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(blob)
        lines = apply_spec(tmp_path)
        assert len(lines) == len(BETA_SPEC)

    def test_verify_installer_keeps_crlf(self, tmp_path: Path):
        path = "deploy/windows/verify-installer.ps1"
        blob = subprocess.run(
            ["git", "show", f"HEAD:{path}"], cwd=REPO_ROOT, capture_output=True, check=True
        ).stdout
        # .gitattributes checks this file out with CRLF; the blob itself is LF.
        blob = blob.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
        target = tmp_path / path
        target.parent.mkdir(parents=True)
        target.write_bytes(blob)
        for entry in BETA_SPEC:
            if isinstance(entry, Replace) and entry.path == path:
                apply_entry(tmp_path, entry)
        after = target.read_bytes()
        assert after.count(b"\r\n") == blob.count(b"\r\n")
        assert after.count(b"\n") == after.count(b"\r\n")

    def test_shortcuts_take_the_beta_name_and_keep_the_target(self, tmp_path: Path):
        paths = ("cmake/install/CPack/CreateCPackNSIS.cmake", "deploy/windows/verify-installer.ps1")
        for path in paths:
            blob = subprocess.run(
                ["git", "show", f"HEAD:{path}"], cwd=REPO_ROOT, capture_output=True, check=True
            ).stdout
            target = tmp_path / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(blob)
        for entry in BETA_SPEC:
            if isinstance(entry, Replace) and entry.path in paths:
                apply_entry(tmp_path, entry)
        nsis = (tmp_path / paths[0]).read_bytes()
        verify = (tmp_path / paths[1]).read_bytes()
        assert b'\\@CMAKE_PROJECT_NAME@.lnk"' not in nsis
        assert b'\\@CMAKE_PROJECT_NAME@ (GPU Safe Mode).lnk"' not in nsis
        assert nsis.count(b'\\QGroundControl QDrive Beta.lnk"') == 2
        assert nsis.count(b'\\QGroundControl QDrive Beta (GPU Safe Mode).lnk"') == 3
        assert nsis.count(b'"$INSTDIR\\bin\\@CMAKE_PROJECT_NAME@.exe"') == 4
        assert b'"QGroundControl QDrive Beta.lnk"' in verify
        assert b'"QGroundControl QDrive Beta (GPU Safe Mode).lnk"' in verify
