"""Tests for tools/beta/make_beta_branch.py — the beta branch generator."""

from __future__ import annotations

import re
import shutil
import subprocess
from typing import TYPE_CHECKING

import pytest
from beta.beta_spec import (
    BETA_SPEC,
    ICON_BACKGROUND_ORANGE,
    ICON_BACKGROUND_PURPLE,
    Copy,
    Replace,
)
from beta.make_beta_branch import BetaError, apply_entry, apply_spec, cut, entry_paths, main
from beta.make_icons import (
    ICONS,
    ORANGE,
    ORANGE_HEX,
    PURPLE,
    icns_frames,
    ico_frames,
    make_icons,
)
from PIL import Image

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
            apply_spec(tmp_path, version=VERSION, spec=spec)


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

    def test_untracked_plugins_qdrive_is_ignored(self, repo: Path):
        (repo / "plugins" / "qdrive").mkdir(parents=True)
        (repo / "plugins" / "qdrive" / "moved.txt").write_text("x\n")
        cut(repo, VERSION, "HEAD", check=True, spec=_spec(), out=_silent)
        sha = cut(repo, VERSION, "HEAD", check=False, spec=_spec(), out=_silent)
        assert git(repo, "rev-parse", f"beta/{VERSION}") == sha

    def test_dirty_tracked_plugins_qdrive_is_ignored(self, repo: Path):
        commit_files(repo, {"plugins/qdrive/f.txt": "a\n"}, "plugin")
        (repo / "plugins" / "qdrive" / "f.txt").write_text("b\n")
        assert git(repo, "status", "--porcelain") == "M plugins/qdrive/f.txt"
        cut(repo, VERSION, "HEAD", check=True, spec=_spec(), out=_silent)

    def test_plugins_qdrive_dirt_plus_other_dirt_is_refused(self, repo: Path):
        (repo / "plugins" / "qdrive").mkdir(parents=True)
        (repo / "plugins" / "qdrive" / "moved.txt").write_text("x\n")
        (repo / "a.txt").write_text("edited\n")
        with pytest.raises(BetaError, match=r"dirty.*a\.txt"):
            cut(repo, VERSION, "HEAD", check=True, spec=_spec(), out=_silent)

    def test_path_that_only_starts_with_plugins_qdrive_is_refused(self, repo: Path):
        (repo / "plugins" / "qdrive-other").mkdir(parents=True)
        (repo / "plugins" / "qdrive-other" / "x.txt").write_text("x\n")
        with pytest.raises(BetaError, match=r"dirty.*qdrive-other"):
            cut(repo, VERSION, "HEAD", check=True, spec=_spec(), out=_silent)

    def test_untracked_file_outside_plugins_qdrive_is_refused_beside_it(self, repo: Path):
        (repo / "plugins" / "qdrive").mkdir(parents=True)
        (repo / "plugins" / "qdrive" / "moved.txt").write_text("x\n")
        (repo / "stray.txt").write_text("x\n")
        with pytest.raises(BetaError, match=r"dirty.*stray\.txt"):
            cut(repo, VERSION, "HEAD", check=False, spec=_spec(), out=_silent)

    def test_version_token_is_filled_in_a_check_and_a_cut(self, repo: Path):
        spec = (Replace("V1", "a.txt", b"alpha", b"alpha @BETA_VERSION@"),)
        applied = []
        cut(repo, VERSION, "HEAD", check=True, spec=spec, out=applied.append)
        assert applied
        cut(repo, VERSION, "HEAD", check=False, spec=spec, out=_silent)
        shown = git(repo, "show", f"beta/{VERSION}:a.txt")
        assert shown == f"alpha {VERSION}\nbeta"

    def test_token_left_in_a_written_file_fails_the_cut(self, repo: Path):
        # The token comes in through a Copy, which is never filled.
        (repo / "tok.txt").write_text("@BETA_VERSION@\n")
        git(repo, "add", "tok.txt")
        git(repo, "commit", "-qm", "tok")
        spec = (Copy("V2", "tok.txt", "out.txt"),)
        with pytest.raises(BetaError, match=r"@BETA_VERSION@"):
            cut(repo, VERSION, "HEAD", check=True, spec=spec, out=_silent)
        with pytest.raises(BetaError, match=r"@BETA_VERSION@"):
            cut(repo, VERSION, "HEAD", check=False, spec=spec, out=_silent)
        assert git(repo, "branch", "--list", "beta/*") == ""
        assert git(repo, "worktree", "list").count("\n") == 0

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


def _icons_here() -> tuple[tuple[str, str], ...]:
    """The icon pairs this machine can check: the .icns needs macOS `iconutil` to unpack."""
    if shutil.which("iconutil"):
        return ICONS
    return tuple(pair for pair in ICONS if not pair[1].endswith(".icns"))


def _images(path: Path) -> dict:
    """Frame key to RGBA image for an .ico, .icns or .png."""
    if path.suffix == ".ico":
        return dict(ico_frames(path))
    if path.suffix == ".icns":
        return dict(icns_frames(path))
    return {"png": Image.open(path).convert("RGBA")}


def _frames(path: Path) -> dict:
    """Frame key to decoded pixels; an .svg is its text."""
    if path.suffix == ".svg":
        return {"svg": path.read_text(encoding="utf-8")}
    return {key: (image.size, image.tobytes()) for key, image in _images(path).items()}


def _pixels(image: Image.Image):
    raw = image.tobytes()
    return (tuple(raw[i : i + 4]) for i in range(0, len(raw), 4))


def _near(a: tuple, b: tuple, radius: int) -> bool:
    return sum((x - y) ** 2 for x, y in zip(a, b, strict=True)) <= radius**2


def _place_copy_sources(root: Path) -> None:
    """Put each Copy source into *root*, from the working tree (the variants may be uncommitted)."""
    for entry in BETA_SPEC:
        if isinstance(entry, Copy):
            target = root / entry.src
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes((REPO_ROOT / entry.src).read_bytes())


class TestBetaSpec:
    def test_entry_ids_are_unique(self):
        ids = [entry.id for entry in BETA_SPEC]
        assert len(ids) == len(set(ids))

    def test_s1_entries_are_present(self):
        wanted = {"I1", "I2", "I3", "W1", "W2", "W3", "W4", "W5", "W6", "W7", "W8"}
        wanted |= {"M1a", "M1b", "M1c", "M2", "M3", "M4", "A1", "A2", "A3", "R1", "K1", "K2"}
        wanted |= {"W9", "W10", "W11", "W12"}
        wanted |= {"C1", "C2", "C3", "C4", "C5", "C6", "F1"}
        wanted |= {"N1a", "N1b", "N1c", "N1d", "N1e", "N1f", "N1g", "N1h", "N1i"}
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
        _place_copy_sources(tmp_path)
        lines = apply_spec(tmp_path, version=VERSION)
        assert len(lines) == len(BETA_SPEC)

    def test_no_packaging_check_finds_the_executable_by_the_bundle_name(self, tmp_path: Path):
        """The beta renames the bundle only, so `<bundle>.stem` is not the executable's name."""
        by_bundle_name = re.compile(r'"MacOS"\s*/\s*[^\s/]+\.stem')
        checks = sorted((REPO_ROOT / "tools/ci/packaging").glob("*.py"))
        found = {
            f"tools/ci/packaging/{check.name}"
            for check in checks
            if by_bundle_name.search(check.read_text())
        }
        # Both are known. A new one needs its own entry in BETA_SPEC.
        assert found == {
            "tools/ci/packaging/macho_bundle_audit.py",
            "tools/ci/packaging/verify_executable.py",
        }
        for path in found:
            target = tmp_path / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes((REPO_ROOT / path).read_bytes())
            for entry in BETA_SPEC:
                if isinstance(entry, Replace) and entry.path == path:
                    apply_entry(tmp_path, entry, VERSION)
            assert not by_bundle_name.search(target.read_text())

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
                apply_entry(tmp_path, entry, VERSION)
        after = target.read_bytes()
        assert after.count(b"\r\n") == blob.count(b"\r\n")
        assert after.count(b"\n") == after.count(b"\r\n")

    def test_footer_entry_sets_the_beta_text_on_the_real_file(self, tmp_path: Path):
        path = "src/Toolbar/SelectViewDropdown.qml"
        blob = subprocess.run(
            ["git", "show", f"HEAD:{path}"], cwd=REPO_ROOT, capture_output=True, check=True
        ).stdout
        target = tmp_path / path
        target.parent.mkdir(parents=True)
        target.write_bytes(blob)
        entry = next(entry for entry in BETA_SPEC if entry.id == "F1")
        apply_entry(tmp_path, entry, VERSION)
        after = target.read_bytes()
        assert b'text: qsTr("QGroundControl QDrive Beta 1.2.3-beta.1")' in after
        assert b"@BETA_VERSION@" not in after
        assert b"QGroundControl.qgcVersion" in after

    def _apply_notice_entries(self, tmp_path: Path) -> dict[str, str]:
        """Apply the update-notice entries (`N1*`) to the real files at HEAD; return the new texts."""
        entries = [e for e in BETA_SPEC if isinstance(e, Replace) and e.id.startswith("N1")]
        assert len(entries) == 9
        for path in {e.path for e in entries}:
            blob = subprocess.run(
                ["git", "show", f"HEAD:{path}"], cwd=REPO_ROOT, capture_output=True, check=True
            ).stdout
            target = tmp_path / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(blob)
        for entry in entries:
            apply_entry(tmp_path, entry, VERSION)
        return {e.path: (tmp_path / e.path).read_text() for e in entries}

    def test_notice_leaves_no_guard_around_the_version_check_start(self, tmp_path: Path):
        text = self._apply_notice_entries(tmp_path)["src/QGCApplication.cc"]
        assert "QGCVersionCheck::instance()->start();" in text
        start = text.index("QGCVersionCheck::instance()->start();")
        before = text[:start].rstrip().splitlines()[-1]
        after = text[start:].splitlines()[1]
        assert not before.lstrip().startswith("#")
        assert not after.lstrip().startswith("#")
        # The other daily-build guard, which names the settings space, is untouched.
        assert "#ifdef QGC_DAILY_BUILD" in text

    def test_notice_points_at_the_beta_channel_and_releases(self, tmp_path: Path):
        text = self._apply_notice_entries(tmp_path)["src/API/QGCCorePlugin.h"]
        assert (
            "https://raw.githubusercontent.com/jackhurley303/qgroundcontrol/beta-channel/latest-version.txt"
            in text
        )
        assert (
            'stableDownloadUrl() const { return QStringLiteral("https://github.com/jackhurley303/qgroundcontrol/releases"); }'
            in text
        )
        assert "s3-us-west-2" not in text
        assert "https://qgroundcontrol.com" not in text

    def test_notice_uses_the_cut_version_and_the_beta_name(self, tmp_path: Path):
        text = self._apply_notice_entries(tmp_path)["src/Utilities/QGCVersionCheck.cc"]
        assert text.count('QStringLiteral("v1.2.3-beta.1")') == 2
        assert "applicationVersion()" not in text
        assert "applicationName()" not in text
        assert 'arg(QStringLiteral("QGroundControl QDrive Beta"), url)' in text
        assert "@BETA_VERSION@" not in text
        assert r"(?:-beta\\.(\\d+))?" in text
        assert "betaNumber.isEmpty() ? kReleaseSegment : betaNumber.toInt()" in text
        assert "constexpr int kReleaseSegment = 0x7fffffff;" in text

    def test_notice_adds_beta_rows_and_keeps_the_old_ones(self, tmp_path: Path):
        text = self._apply_notice_entries(tmp_path)["test/Utilities/QGCVersionCheckTest.cc"]
        for row in (
            '"beta newer") << "v5.2.0-beta.2" << "v5.2.0-beta.3" << true',
            '"beta numeric not lexical") << "v5.2.0-beta.9" << "v5.2.0-beta.10" << true',
            '"beta equal") << "v5.2.0-beta.2" << "v5.2.0-beta.2" << false',
            '"beta unreadable file") << "v5.2.0-beta.2" << "<html>404</html>" << false',
            '"beta to its release") << "v5.2.0-beta.3" << "v5.2.0" << true',
            '"release to its beta") << "v5.2.0" << "v5.2.0-beta.3" << false',
            '"next beta to older release") << "v5.2.1-beta.1" << "v5.2.0" << false',
            '"release after notified beta") << "v5.2.0" << "v5.2.0-beta.3" << true',
            '"beta already notified") << "v5.2.0-beta.3" << "v5.2.0-beta.3" << false',
        ):
            assert row in text
        assert '"numeric not lexical") << "v5.9.0" << "v5.10.0" << true' in text
        assert '"corrupt setting") << "v5.2.0" << "junk" << true' in text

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
                apply_entry(tmp_path, entry, VERSION)
        nsis = (tmp_path / paths[0]).read_bytes()
        verify = (tmp_path / paths[1]).read_bytes()
        assert b'\\@CMAKE_PROJECT_NAME@.lnk"' not in nsis
        assert b'\\@CMAKE_PROJECT_NAME@ (GPU Safe Mode).lnk"' not in nsis
        assert nsis.count(b'\\QGroundControl QDrive Beta.lnk"') == 2
        assert nsis.count(b'\\QGroundControl QDrive Beta (GPU Safe Mode).lnk"') == 3
        assert nsis.count(b'"$INSTDIR\\bin\\@CMAKE_PROJECT_NAME@.exe"') == 4
        assert b'"QGroundControl QDrive Beta.lnk"' in verify
        assert b'"QGroundControl QDrive Beta (GPU Safe Mode).lnk"' in verify

    def test_every_icon_differs_from_its_mainline_file(self, tmp_path: Path):
        """The beta tree holds each icon with bytes that differ from the mainline icon."""
        icon_paths = {
            "deploy/windows/WindowsQGC.ico",
            "resources/icons/qgroundcontrol.ico",
            "deploy/macos/qgroundcontrol.icns",
            "deploy/linux/QGroundControl_256.png",
            "deploy/linux/QGroundControl.svg",
            "android/res/values/ic_launcher_colors.xml",
        }
        written = {entry.dest if isinstance(entry, Copy) else entry.path for entry in BETA_SPEC}
        assert icon_paths <= written
        mainline = {}
        for path in icon_paths:
            blob = subprocess.run(
                ["git", "show", f"HEAD:{path}"], cwd=REPO_ROOT, capture_output=True, check=True
            ).stdout
            target = tmp_path / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(blob)
            mainline[path] = blob
        # Entries that touch other files are out of scope here: apply only the icon entries.
        _place_copy_sources(tmp_path)
        for entry in BETA_SPEC:
            if (entry.dest if isinstance(entry, Copy) else entry.path) in icon_paths:
                apply_entry(tmp_path, entry, VERSION)
        for path in icon_paths:
            assert (tmp_path / path).read_bytes() != mainline[path], path

    def test_variant_icons_are_what_make_icons_makes(self, tmp_path: Path):
        """The variants on disk match a fresh run, frame by frame, so a mainline change shows up.

        Decoded pixels are compared, not encoded bytes, so a Pillow or zlib change does not
        fail it. The variants are read from the working tree: that is what `make_icons.py`
        just wrote and what the next commit takes.
        """
        for src, _name in _icons_here():
            blob = subprocess.run(
                ["git", "show", f"HEAD:{src}"], cwd=REPO_ROOT, capture_output=True, check=True
            ).stdout
            target = tmp_path / src
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(blob)
        for path in make_icons(tmp_path, _icons_here()):
            checked_in = REPO_ROOT / "tools/beta/icons" / path.name
            fresh, kept = _frames(path), _frames(checked_in)
            assert fresh.keys() == kept.keys(), path.name
            for key in fresh:
                assert fresh[key] == kept[key], f"{path.name} {key}"

    def test_each_variant_keeps_every_size_of_its_mainline_icon(self):
        for src, name in _icons_here():
            mainline = set(_frames(REPO_ROOT / src))
            beta = set(_frames(REPO_ROOT / "tools/beta/icons" / name))
            if name.endswith(".icns"):
                mainline.discard(48)  # an .icns has no PNG chunk for 48x48
            assert mainline == beta, name

    def test_plate_turns_orange_and_no_purple_is_left(self, tmp_path: Path):
        for src, name in _icons_here():
            if name.endswith(".svg"):
                continue
            mainline_path = tmp_path / src.rsplit("/", 1)[-1]
            mainline_path.write_bytes(
                subprocess.run(
                    ["git", "show", f"HEAD:{src}"], cwd=REPO_ROOT, capture_output=True, check=True
                ).stdout
            )
            before, after = _images(mainline_path), _images(REPO_ROOT / "tools/beta/icons" / name)
            biggest = max(after, key=lambda k: after[k].size)
            centre = (after[biggest].size[0] // 2, after[biggest].size[1] // 2)
            # The centre of the Q is plate: purple on mainline, exactly orange on the beta.
            assert _near(before[biggest].getpixel(centre)[:3], PURPLE, 12), name
            assert after[biggest].getpixel(centre)[:3] == ORANGE, name
            for key, image in after.items():
                for red, green, blue, alpha in _pixels(image):
                    if alpha >= 64:  # below that, 8-bit premultiplied storage garbles the colour
                        assert not _near((red, green, blue), PURPLE, 25), f"{name} {key}"

    def test_android_background_matches_the_script_colour(self):
        assert ICON_BACKGROUND_ORANGE == ORANGE_HEX
        assert "#{:02X}{:02X}{:02X}".format(*PURPLE) == ICON_BACKGROUND_PURPLE
