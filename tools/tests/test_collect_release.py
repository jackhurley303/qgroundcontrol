"""Tests for tools/beta/collect_release.py — checked release assets and the draft command.

No test touches the network or runs `gh`: the download is a function the tests replace, and the
readers that open a real .dmg, .apk, AppImage or installer are replaced with fixtures.
"""

from __future__ import annotations

import hashlib
import json
import plistlib
import subprocess
import sys
from pathlib import Path

import pytest
from beta import collect_release as cr
from beta.beta_spec import PACKAGE_NAME

VERSION = "5.2.0-beta.1"
_REAL_RUN_INFO = cr.gh_run_info
_REAL_DOWNLOAD = cr.gh_download
_REAL_RUN = cr._run


def _run_info(branch: str = f"beta/{VERSION}"):
    return lambda _run_id, _repo: {"headBranch": branch, "headSha": "abc123"}


@pytest.fixture(autouse=True)
def _no_gh(monkeypatch: pytest.MonkeyPatch):
    """Every test starts with `gh` unreachable: a call that is not mocked fails the test."""

    def refuse(cmd, *_a, **_k):
        raise AssertionError(f"unmocked subprocess call: {cmd}")

    monkeypatch.setattr(subprocess, "run", refuse)
    monkeypatch.setattr(cr, "gh_run_info", _run_info())
    monkeypatch.setattr(cr, "gh_download", lambda *_a: pytest.fail("unmocked gh_download"))


UPSTREAM = "org.mavlink.qgroundcontrol"


def _plist(bundle_id: str = PACKAGE_NAME, short: str = "5.2.0", build: str = "5.2.0") -> bytes:
    return plistlib.dumps(
        {
            "CFBundleIdentifier": bundle_id,
            "CFBundleShortVersionString": short,
            "CFBundleVersion": build,
        }
    )


def _badging(package: str = PACKAGE_NAME, version: str = "5.2.0") -> str:
    return f"package: name='{package}' versionCode='520' versionName='{version}' platformBuildVersionName='15'\n"


TEAM = "ABCDE12345"


def _macos_app(
    *,
    plist: bytes | None = None,
    verify: tuple[int, str] = (0, ""),
    adhoc: bool = False,
    team: str = TEAM,
    authority: str = "Developer ID Application: Example Org",
    flags: str = "runtime",
    entitlements: dict | None = None,
    spctl: tuple[int, str] | None = None,
    stapler: tuple[int, str] = (0, "The validate action worked!"),
) -> cr.MacosApp:
    """A signed, notarized, stapled app by default; each argument breaks one thing."""
    if adhoc:
        details = "CodeDirectory v=20400 flags=0x2(adhoc) hashes=1+3\nSignature=adhoc\nTeamIdentifier=not set\n"
    else:
        details = (
            f"CodeDirectory v=20500 flags=0x10000({flags}) hashes=1+3\n"
            f"Authority={authority} ({team})\nAuthority=Apple Root CA\nTeamIdentifier={team}\n"
        )
    if entitlements is None:
        entitlements = {"com.apple.security.cs.disable-library-validation": True}
    return cr.MacosApp(
        plist=plist if plist is not None else _plist(),
        verify=verify,
        details=details,
        entitlements=plistlib.dumps(entitlements) if entitlements else b"",
        spctl=spctl
        or (0, "accepted\nsource=Notarized Developer ID\norigin=Developer ID Application\n"),
        stapler=stapler,
    )


@pytest.fixture(autouse=True)
def _expected_team(monkeypatch: pytest.MonkeyPatch):
    monkeypatch.setattr(cr, "MACOS_TEAM_ID", TEAM)


_METAINFO = (
    '<component><releases><release version="5.2.0" date="2026-12-01"/></releases></component>'
)


def _exe(name: str = PACKAGE_NAME, version: str = "5.2.0.0") -> bytes:
    """The bytes of a QGroundControl.exe: binary noise around the embedded manifest element."""
    manifest = f'<assemblyIdentity type="win32" name="{name}" version="{version}" processorArchitecture="*">'
    return b"MZ\x00\x00noise\x00" + manifest.encode() + b"\x00tail"


class TestMacosSignature:
    def test_signed_notarized_app_passes(self):
        assert cr.check_macos_signature(_macos_app()) == []

    def test_extra_entitlements_pass(self):
        ent = {
            "com.apple.security.cs.disable-library-validation": True,
            "com.apple.security.personal-information.location": True,
        }
        assert cr.check_macos_signature(_macos_app(entitlements=ent)) == []

    def test_ad_hoc_signature_fails(self):
        problems = cr.check_macos_signature(_macos_app(adhoc=True))
        assert any("ad-hoc" in p for p in problems)
        assert not any("wrong team" in p for p in problems)

    def test_other_team_fails(self):
        problems = cr.check_macos_signature(_macos_app(team="ZZZZZ99999"))
        assert [p for p in problems if "wrong team" in p and TEAM in p]
        assert len(problems) == 1

    def test_not_a_developer_id_authority_fails(self):
        problems = cr.check_macos_signature(_macos_app(authority="Apple Development: Someone"))
        assert any("Developer ID Application" in p for p in problems)

    def test_no_runtime_flag_fails(self):
        problems = cr.check_macos_signature(_macos_app(flags="library-validation"))
        assert any("hardened runtime" in p for p in problems)

    def test_no_entitlements_fails(self):
        problems = cr.check_macos_signature(_macos_app(entitlements={}))
        assert any("disable-library-validation" in p for p in problems)

    def test_entitlement_false_or_other_key_fails(self):
        for ent in (
            {"com.apple.security.cs.disable-library-validation": False},
            {"com.apple.security.personal-information.location": True},
        ):
            problems = cr.check_macos_signature(_macos_app(entitlements=ent))
            assert any("disable-library-validation" in p for p in problems)

    def test_garbage_entitlements_fail(self):
        app = _macos_app()
        app = cr.MacosApp(**{**app.__dict__, "entitlements": b"not a plist"})
        assert any("disable-library-validation" in p for p in cr.check_macos_signature(app))

    def test_not_notarized_fails(self):
        problems = cr.check_macos_signature(
            _macos_app(spctl=(3, "rejected\nsource=Unnotarized Developer ID\n"))
        )
        assert any("not notarized" in p for p in problems)

    def test_not_stapled_fails(self):
        problems = cr.check_macos_signature(
            _macos_app(stapler=(65, "does not have a ticket stapled to it."))
        )
        assert any("not stapled" in p for p in problems)

    def test_verify_failure_fails(self):
        problems = cr.check_macos_signature(_macos_app(verify=(1, "a sealed resource is missing")))
        assert any("--verify" in p for p in problems)

    def test_multi_flag_runtime_passes(self):
        assert cr.check_macos_signature(_macos_app(flags="library-validation,runtime")) == []

    def test_spctl_zero_exit_without_notarized_source_fails(self):
        problems = cr.check_macos_signature(
            _macos_app(spctl=(0, "accepted\nsource=Developer ID\n"))
        )
        assert any("not notarized" in p for p in problems)

    def test_details_without_team_identifier_fail(self):
        app = _macos_app()
        details = "\n".join(
            line for line in app.details.splitlines() if not line.startswith("TeamIdentifier=")
        )
        app = cr.MacosApp(**{**app.__dict__, "details": details})
        assert any("wrong team" in p for p in cr.check_macos_signature(app))

    def test_empty_team_id_fails_naming_the_constant(self, monkeypatch: pytest.MonkeyPatch):
        monkeypatch.setattr(cr, "MACOS_TEAM_ID", "")
        problems = cr.check_macos_signature(_macos_app())
        assert len(problems) == 1 and "MACOS_TEAM_ID" in problems[0]

    def test_the_shipped_team_constant_is_a_string(self):
        from beta import beta_spec

        assert isinstance(beta_spec.MACOS_TEAM_ID, str)

    def test_collect_refuses_an_unsigned_macos_build_and_copies_nothing(self, tmp_path: Path):
        out = tmp_path / "out"
        readers = _readers(macos=lambda _p: _macos_app(adhoc=True))
        with pytest.raises(cr.CollectError, match="macos: ad-hoc"):
            cr.collect(VERSION, ["1"], out, download=_fake_download(), readers=readers)
        assert not out.exists()

    def test_main_has_no_flag_that_skips_the_check(self):
        with pytest.raises(SystemExit):
            cr.main([VERSION, "1", "--skip-signing-check"])


class TestMacosReader:
    def _fake(self, monkeypatch: pytest.MonkeyPatch, tmp_path: Path, fail_in_codesign=False):
        calls: list[list[str]] = []
        mount = tmp_path / "mnt"
        (mount / "Beta.app" / "Contents").mkdir(parents=True)
        (mount / "Beta.app" / "Contents" / "Info.plist").write_bytes(_plist())
        monkeypatch.setattr(sys, "platform", "darwin")
        monkeypatch.setattr(cr.tempfile, "mkdtemp", lambda: str(mount))

        def fake_run(cmd, **_kw):
            calls.append(cmd)
            if cmd[0] == "codesign" and fail_in_codesign:
                raise OSError("codesign gone")
            return subprocess.CompletedProcess(
                cmd, 0, stdout=b"" if cmd[1] == "-d" else "", stderr=""
            )

        monkeypatch.setattr(cr, "_run", lambda cmd, timeout=None: calls.append(cmd) or "")
        monkeypatch.setattr(cr.subprocess, "run", fake_run)
        return calls

    def test_reads_every_tool_and_detaches(self, monkeypatch: pytest.MonkeyPatch, tmp_path: Path):
        calls = self._fake(monkeypatch, tmp_path)
        app = cr.read_macos_app(Path("x.dmg"))
        tools = [c[0] for c in calls]
        assert tools[0] == "hdiutil" and tools[-1] == "hdiutil"
        assert calls[-1][1] == "detach"
        assert {"codesign", "spctl", "xcrun"} <= set(tools)
        assert app.plist == _plist()

    @pytest.mark.parametrize("names", [[], ["A.app", "B.app"]])
    def test_a_dmg_without_exactly_one_app_is_refused(
        self, monkeypatch: pytest.MonkeyPatch, tmp_path: Path, names: list[str]
    ):
        calls = self._fake(monkeypatch, tmp_path)
        import shutil

        shutil.rmtree(tmp_path / "mnt" / "Beta.app")
        for name in names:
            (tmp_path / "mnt" / name).mkdir()
        with pytest.raises(cr.CollectError, match=f"holds {len(names)} app bundles"):
            cr.read_macos_app(Path("x.dmg"))
        assert calls[-1][:2] == ["hdiutil", "detach"]

    def test_a_failed_attach_still_tries_to_detach(
        self, monkeypatch: pytest.MonkeyPatch, tmp_path: Path
    ):
        calls = self._fake(monkeypatch, tmp_path)

        def failing_run(cmd, timeout=None):
            calls.append(cmd)
            raise cr.CollectError("hdiutil attach failed (1)")

        monkeypatch.setattr(cr, "_run", failing_run)
        with pytest.raises(cr.CollectError, match="attach failed"):
            cr.read_macos_app(Path("x.dmg"))
        assert [c[:2] for c in calls].count(["hdiutil", "detach"]) >= 1

    def test_an_attach_timeout_is_named_and_detaches(
        self, monkeypatch: pytest.MonkeyPatch, tmp_path: Path
    ):
        self._fake(monkeypatch, tmp_path)
        monkeypatch.setattr(cr, "_run", _REAL_RUN)  # the real `_run` over a faked subprocess
        seen: list[list[str]] = []

        def run(cmd, **kw):
            seen.append(cmd)
            if cmd[1] == "attach":
                raise subprocess.TimeoutExpired(cmd, kw["timeout"])
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        monkeypatch.setattr(cr.subprocess, "run", run)
        with pytest.raises(cr.CollectError, match="hdiutil attach timed out after 120 seconds"):
            cr.read_macos_app(Path("x.dmg"))
        assert seen[-1][:2] == ["hdiutil", "detach"]

    def test_a_failed_detach_warns_and_keeps_the_result(
        self, monkeypatch: pytest.MonkeyPatch, tmp_path: Path, capsys
    ):
        self._fake(monkeypatch, tmp_path)
        real = cr.subprocess.run

        def run(cmd, **kw):
            if cmd[0] == "hdiutil":
                return subprocess.CompletedProcess(cmd, 16, stdout=b"", stderr=b"busy")
            return real(cmd, **kw)

        monkeypatch.setattr(cr.subprocess, "run", run)
        assert cr.read_macos_app(Path("x.dmg")).plist == _plist()
        err = capsys.readouterr().err
        assert "warning: hdiutil detach of" in err and str(tmp_path / "mnt") in err

    def test_a_failing_detach_does_not_hide_the_result(
        self, monkeypatch: pytest.MonkeyPatch, tmp_path: Path
    ):
        self._fake(monkeypatch, tmp_path)
        real = cr.subprocess.run

        def run(cmd, **kw):
            if cmd[0] == "hdiutil":
                raise OSError("detach broke")
            return real(cmd, **kw)

        monkeypatch.setattr(cr.subprocess, "run", run)
        monkeypatch.setattr(cr.os, "rmdir", lambda _p: (_ for _ in ()).throw(OSError("busy")))
        assert cr.read_macos_app(Path("x.dmg")).plist == _plist()

    def test_a_timeout_is_a_named_refusal(self, monkeypatch: pytest.MonkeyPatch, tmp_path: Path):
        calls = self._fake(monkeypatch, tmp_path)
        real = cr.subprocess.run

        def run(cmd, **kw):
            if cmd[0] == "spctl":
                raise subprocess.TimeoutExpired(cmd, kw["timeout"])
            return real(cmd, **kw)

        monkeypatch.setattr(cr.subprocess, "run", run)
        assert any(
            "spctl timed out" in p
            for p in cr.check_artifact(cr.PLATFORMS[0], Path("x.dmg"), {"macos": cr.read_macos_app})
        )
        assert calls[-1][:2] == ["hdiutil", "detach"]

    def test_detaches_when_a_tool_cannot_run(self, monkeypatch: pytest.MonkeyPatch, tmp_path: Path):
        calls = self._fake(monkeypatch, tmp_path, fail_in_codesign=True)
        with pytest.raises(cr.CollectError, match="codesign"):
            cr.read_macos_app(Path("x.dmg"))
        assert calls[-1][:2] == ["hdiutil", "detach"]


class TestPlist:
    def test_beta_plist_passes(self):
        assert cr.check_macos_plist(_plist()) == []

    def test_upstream_bundle_id_fails(self):
        problems = cr.check_macos_plist(_plist(bundle_id=UPSTREAM))
        assert len(problems) == 1
        assert UPSTREAM in problems[0]

    def test_zero_version_fails(self):
        assert cr.check_macos_plist(_plist(short="0.0.0", build="0.0.0"))

    def test_garbage_fails(self):
        assert cr.check_macos_plist(b"not a plist")


class TestAndroid:
    def test_beta_manifest_passes(self):
        assert cr.check_android_badging(_badging()) == []

    def test_upstream_package_fails(self):
        problems = cr.check_android_badging(_badging(package=UPSTREAM))
        assert len(problems) == 1
        assert UPSTREAM in problems[0]

    def test_v0_version_fails(self):
        assert cr.check_android_badging(_badging(version="v0.0.0"))

    def test_no_package_line_fails(self):
        assert cr.check_android_badging("application-label:'x'\n")


class TestAppImage:
    def test_beta_desktop_file_passes(self):
        assert cr.check_appimage([f"{PACKAGE_NAME}.desktop"], _METAINFO) == []

    def test_upstream_desktop_file_fails(self):
        problems = cr.check_appimage([f"{UPSTREAM}.desktop"], _METAINFO)
        assert any(f"{PACKAGE_NAME}.desktop" in p for p in problems)
        assert any("upstream" in p for p in problems)

    def test_zero_version_fails(self):
        assert cr.check_appimage([f"{PACKAGE_NAME}.desktop"], _METAINFO.replace("5.2.0", "0.0.0"))

    def test_missing_metainfo_fails(self):
        assert cr.check_appimage([f"{PACKAGE_NAME}.desktop"], "")


class TestWindowsExe:
    def test_beta_exe_passes(self):
        assert cr.check_windows_exe(_exe()) == []

    def test_upstream_identity_fails(self):
        problems = cr.check_windows_exe(_exe(name="org.mavlink.qgroundcontrol"))
        assert len(problems) == 1
        assert "manifest name is 'org.mavlink.qgroundcontrol'" in problems[0]

    def test_exe_without_beta_identity_fails(self):
        problems = cr.check_windows_exe(b"MZ\x00\x00 QGroundControl 5.2.0.0 no manifest here")
        assert problems == ["QGroundControl.exe holds no assemblyIdentity manifest element"]

    def test_zero_version_fails(self):
        problems = cr.check_windows_exe(_exe(version="0.0.0.0"))
        assert len(problems) == 1
        assert "manifest version" in problems[0]
        assert "v0.0.0" in problems[0]

    def test_dependency_identity_first_fails_closed(self):
        dependency = (
            b'<assemblyIdentity type="win32" name="Microsoft.Windows.Common-Controls" '
            b'version="6.0.0.0"/>'
        )
        problems = cr.check_windows_exe(dependency + _exe())
        assert len(problems) == 1
        assert "manifest name is 'Microsoft.Windows.Common-Controls'" in problems[0]

    def test_single_quoted_manifest_fails_closed(self):
        manifest = f"<assemblyIdentity type='win32' name='{PACKAGE_NAME}' version='5.2.0.0'>"
        assert cr.check_windows_exe(b"MZ\x00" + manifest.encode())


class TestVersion:
    @pytest.mark.parametrize("value", ["v0.0.0", "0.0.0", "0.0.0-dirty", None, "  "])
    def test_refused(self, value):
        assert cr.check_version(value, "x")

    @pytest.mark.parametrize("value", ["5.2.0", "v5.2.0-dev", "0.0.10"])
    def test_accepted(self, value):
        assert cr.check_version(value, "x") == []


def test_upstream_package_comes_from_beta_spec():
    assert cr.UPSTREAM_PACKAGE == UPSTREAM


def _fake_download(skip: str | None = None, extra_apk: bool = False, split: bool = False):
    """A stand-in for `gh run download`: write the named files, call nothing external."""

    def download(run_id: str, dest: Path, repo: str | None) -> None:
        for platform in cr.PLATFORMS:
            if platform.key == skip:
                continue
            if split and (platform.key in ("macos", "android")) != (run_id == "1"):
                continue  # run 1 holds macOS and Android; run 2 holds the rest
            folder = dest / platform.ci_artifact
            folder.mkdir(parents=True, exist_ok=True)
            (folder / platform.filename).write_bytes(f"{platform.key} bytes".encode())
        if extra_apk:
            other = dest / "QGroundControl-mac-arm64-v8a"
            other.mkdir()
            (other / "QGroundControl.apk").write_bytes(b"other")

    return download


def _readers(**overrides):
    readers = {
        "macos": lambda _p: _macos_app(),
        "android": lambda _p: _badging(),
        "linux-x86_64": lambda _p: ([f"{PACKAGE_NAME}.desktop"], _METAINFO),
        "windows-x64": lambda _p: _exe(),
    }
    readers.update(overrides)
    return readers


class TestCollect:
    def test_writes_renamed_files_and_sums(self, tmp_path: Path):
        out = tmp_path / "out"
        lines: list[str] = []
        files = cr.collect(
            VERSION,
            ["1", "2"],
            out,
            download=_fake_download(split=True),
            readers=_readers(),
            out=lines.append,
        )
        names = sorted(p.name for p in files)
        assert names == sorted(
            [
                f"QGroundControl-QDrive-Beta-{VERSION}-macos.dmg",
                f"QGroundControl-QDrive-Beta-{VERSION}-windows-x64.exe",
                f"QGroundControl-QDrive-Beta-{VERSION}-linux-x86_64.AppImage",
                f"QGroundControl-QDrive-Beta-{VERSION}-android.apk",
                "SHA256SUMS.txt",
            ]
        )
        sums = (out / "SHA256SUMS.txt").read_text().splitlines()
        assert len(sums) == 4
        digest, name = sums[0].split("  ")
        assert digest == hashlib.sha256((out / name).read_bytes()).hexdigest()

    def test_upstream_package_id_artifact_fails_and_copies_nothing(self, tmp_path: Path):
        out = tmp_path / "out"
        readers = _readers(android=lambda _p: _badging(package=UPSTREAM))
        with pytest.raises(cr.CollectError, match=r"android.*org\.mavlink\.qgroundcontrol"):
            cr.collect(VERSION, ["1"], out, download=_fake_download(), readers=readers)
        assert not out.exists()

    def test_upstream_bundle_id_fails_naming_macos(self, tmp_path: Path):
        readers = _readers(macos=lambda _p: _macos_app(plist=_plist(bundle_id=UPSTREAM)))
        with pytest.raises(cr.CollectError, match="macos"):
            cr.collect(VERSION, ["1"], tmp_path / "out", download=_fake_download(), readers=readers)

    def test_v0_0_0_fails(self, tmp_path: Path):
        readers = _readers(android=lambda _p: _badging(version="v0.0.0"))
        with pytest.raises(cr.CollectError, match=r"v0\.0\.0"):
            cr.collect(VERSION, ["1"], tmp_path / "out", download=_fake_download(), readers=readers)

    @pytest.mark.parametrize("skip", [p.key for p in cr.PLATFORMS])
    def test_missing_platform_fails_and_names_it(self, tmp_path: Path, skip: str):
        with pytest.raises(cr.CollectError, match=f"missing platform: {skip}"):
            cr.collect(
                VERSION,
                ["1"],
                tmp_path / "out",
                download=_fake_download(skip=skip),
                readers=_readers(),
            )

    def test_two_copies_of_a_file_fail(self, tmp_path: Path):
        with pytest.raises(cr.CollectError, match=r"copies of QGroundControl\.apk"):
            cr.collect(
                VERSION,
                ["1"],
                tmp_path / "out",
                download=_fake_download(extra_apk=True),
                readers=_readers(),
            )

    def test_bad_version_string_refused_before_download(self, tmp_path: Path):
        def boom(*_a):
            raise AssertionError("download must not run")

        with pytest.raises(cr.CollectError, match=r"not <X\.Y\.Z>-beta"):
            cr.collect("5.2.0", ["1"], tmp_path / "out", download=boom, readers=_readers())

    def test_reader_error_is_a_failed_check(self, tmp_path: Path):
        def reader(_p):
            raise cr.CollectError("the APK check needs aapt2")

        with pytest.raises(cr.CollectError, match="android: the APK check needs aapt2"):
            cr.collect(
                VERSION,
                ["1"],
                tmp_path / "out",
                download=_fake_download(),
                readers=_readers(android=reader),
            )


class TestDraftCommand:
    def test_prints_the_draft_command(self, tmp_path: Path):
        files = [tmp_path / "a.dmg", tmp_path / "SHA256SUMS.txt"]
        cmd = cr.draft_command(VERSION, files, None, tmp_path)
        assert cmd.startswith(
            f"gh release create v{VERSION} --draft --prerelease --target beta/{VERSION}"
        )
        assert f"--notes-file {tmp_path}/deploy/beta/INSTALL.md" in cmd
        assert str(files[0].resolve()) in cmd

    def test_relative_asset_paths_become_absolute(self, tmp_path: Path, monkeypatch):
        monkeypatch.chdir(tmp_path)
        cmd = cr.draft_command(VERSION, [Path("rel.dmg")], None, tmp_path)
        assert f"{tmp_path.resolve()}/rel.dmg" in cmd

    def test_repo_flag_is_passed(self, tmp_path: Path):
        assert "--repo owner/fork" in cr.draft_command(
            VERSION, [tmp_path / "a"], "owner/fork", tmp_path
        )


class TestMain:
    def test_draft_release_only_prints(
        self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys
    ):
        commands: list[list[str]] = []

        def no_subprocess(cmd, *_a, **_k):
            commands.append(list(cmd))
            raise AssertionError(f"unexpected subprocess: {cmd}")

        monkeypatch.setattr(subprocess, "run", no_subprocess)
        monkeypatch.setattr(cr, "gh_download", _fake_download())
        monkeypatch.setattr(cr, "check_artifact", lambda platform, path, readers=None: [])
        rc = cr.main([VERSION, "1", "--out", str(tmp_path / "o"), "--draft-release"])
        out = capsys.readouterr().out
        assert rc == 0
        assert commands == []
        assert f"gh release create v{VERSION} --draft" in out

    def test_failure_exits_nonzero_with_message(
        self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys
    ):
        monkeypatch.setattr(cr, "gh_download", _fake_download(skip="android"))
        rc = cr.main([VERSION, "1", "--out", str(tmp_path / "o")])
        assert rc == 1
        assert "missing platform: android" in capsys.readouterr().err


class TestGhDownload:
    def test_command_shape_and_no_release_command(
        self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
    ):
        seen: list[list[str]] = []
        monkeypatch.setattr(cr, "_run", lambda cmd: seen.append(cmd) or "")
        _REAL_DOWNLOAD("77", tmp_path, "owner/fork")
        (cmd,) = seen
        assert cmd[:4] == ["gh", "run", "download", "77"]
        assert "release" not in cmd
        assert cmd.count("--pattern") == len(cr.PLATFORMS)
        assert cmd[cmd.index("--repo") + 1] == "owner/fork"


def _collect(tmp_path: Path, run_ids=("1",), **kwargs):
    kwargs.setdefault("download", _fake_download())
    kwargs.setdefault("readers", _readers())
    return cr.collect(VERSION, list(run_ids), tmp_path / "out", **kwargs)


class TestRunBranch:
    def test_wrong_branch_fails_and_names_the_run(self, tmp_path: Path):
        with pytest.raises(cr.CollectError, match=r"run 42 built 'master'"):
            _collect(tmp_path, ["42"], run_info=_run_info("master"))
        assert not (tmp_path / "out").exists()

    def test_other_beta_version_fails(self, tmp_path: Path):
        with pytest.raises(cr.CollectError, match=r"run 1 built 'beta/5\.2\.0-beta\.2'"):
            _collect(tmp_path, run_info=_run_info("beta/5.2.0-beta.2"))

    def test_wrong_branch_stops_before_any_download(self, tmp_path: Path):
        def boom(*_a):
            raise AssertionError("download must not run")

        with pytest.raises(cr.CollectError, match="run 1"):
            _collect(tmp_path, run_info=_run_info("master"), download=boom)

    def test_gh_run_view_command_shape(self, monkeypatch: pytest.MonkeyPatch):
        seen: list[list[str]] = []
        monkeypatch.setattr(
            cr, "_run", lambda cmd: seen.append(cmd) or json.dumps({"headBranch": "b"})
        )
        assert _REAL_RUN_INFO("9", "owner/fork") == {"headBranch": "b"}
        assert seen == [
            ["gh", "run", "view", "9", "--json", "headBranch,headSha", "--repo", "owner/fork"]
        ]

    def test_repo_is_passed_to_run_info(self, tmp_path: Path):
        calls: list[tuple[str, str | None]] = []

        def recording(run_id: str, repo: str | None) -> dict:
            calls.append((run_id, repo))
            return {"headBranch": f"beta/{VERSION}", "headSha": "abc123"}

        _collect(
            tmp_path,
            ["1", "2"],
            repo="owner/name",
            run_info=recording,
            download=_fake_download(split=True),
        )
        assert calls == [("1", "owner/name"), ("2", "owner/name")]

    def test_gh_run_view_bad_json(self, monkeypatch: pytest.MonkeyPatch):
        monkeypatch.setattr(cr, "_run", lambda _cmd: "not json")
        with pytest.raises(cr.CollectError, match="no JSON"):
            _REAL_RUN_INFO("9", None)


class TestUncaughtCases:
    def test_missing_gh_is_a_collect_error(self, monkeypatch: pytest.MonkeyPatch):
        def no_such_file(*_a, **_k):
            raise FileNotFoundError(2, "No such file or directory: 'gh'")

        monkeypatch.setattr(subprocess, "run", no_such_file)
        with pytest.raises(cr.CollectError, match="gh could not run"):
            cr._run(["gh", "--version"])

    def test_missing_gh_exits_1_from_main(
        self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys
    ):
        # The undo drops the autouse stubs. The next line patches subprocess.run again, so no
        # real process runs.
        monkeypatch.undo()
        monkeypatch.setattr(
            subprocess, "run", lambda *_a, **_k: (_ for _ in ()).throw(FileNotFoundError("gh"))
        )
        rc = cr.main([VERSION, "1", "--out", str(tmp_path / "o")])
        assert rc == 1
        assert "error: run 1: gh could not run" in capsys.readouterr().err

    @pytest.mark.parametrize("value", [5, 5.2, ["5.2.0"], {"a": 1}])
    def test_non_string_plist_version_does_not_raise(self, value):
        assert cr.check_version(value, "x") == []
        data = plistlib.dumps(
            {
                "CFBundleIdentifier": PACKAGE_NAME,
                "CFBundleShortVersionString": value,
                "CFBundleVersion": "5.2.0",
            }
        )
        assert isinstance(cr.check_macos_plist(data), list)

    def test_repeated_run_id_is_refused_up_front(self, tmp_path: Path):
        def boom(*_a):
            raise AssertionError("no gh call before the duplicate is refused")

        with pytest.raises(cr.CollectError, match="named twice"):
            _collect(tmp_path, ["7", "7"], download=boom, run_info=boom)


class TestReadersNeedTheirTools:
    def test_aapt2_missing(self, monkeypatch: pytest.MonkeyPatch):
        monkeypatch.setattr(cr.shutil, "which", lambda _n: None)
        monkeypatch.delenv("ANDROID_SDK_ROOT", raising=False)
        monkeypatch.delenv("ANDROID_HOME", raising=False)
        with pytest.raises(cr.CollectError, match="aapt2"):
            cr.read_android_badging(Path("x.apk"))

    def test_unsquashfs_missing(self, monkeypatch: pytest.MonkeyPatch):
        monkeypatch.setattr(cr.shutil, "which", lambda _n: None)
        with pytest.raises(cr.CollectError, match="unsquashfs"):
            cr.read_appimage(Path("x.AppImage"))

    def test_7zip_missing(self, monkeypatch: pytest.MonkeyPatch):
        monkeypatch.setattr(cr.shutil, "which", lambda _n: None)
        with pytest.raises(cr.CollectError, match="7zz"):
            cr.read_windows_exe(Path("x.exe"))

    def test_exe_read_from_the_extract(self, monkeypatch: pytest.MonkeyPatch):
        monkeypatch.setattr(cr.shutil, "which", lambda _n: "/usr/bin/7zz")

        def fake_run(cmd: list[str]) -> str:
            out = Path(next(c for c in cmd if c.startswith("-o"))[2:])
            (out / "bin").mkdir()
            (out / "bin" / "QGroundControl.exe").write_bytes(b"exe-bytes")
            return ""

        monkeypatch.setattr(cr, "_run", fake_run)
        assert cr.read_windows_exe(Path("x.exe")) == b"exe-bytes"

    def test_exe_missing_from_the_extract(self, monkeypatch: pytest.MonkeyPatch):
        monkeypatch.setattr(cr.shutil, "which", lambda _n: "/usr/bin/7zz")
        monkeypatch.setattr(cr, "_run", lambda _cmd: "")
        with pytest.raises(cr.CollectError, match=r"bin/QGroundControl\.exe"):
            cr.read_windows_exe(Path("x.exe"))

    def test_7zip_failure_propagates(self, monkeypatch: pytest.MonkeyPatch):
        monkeypatch.setattr(cr.shutil, "which", lambda _n: "/usr/bin/7zz")

        def failing_run(_cmd: list[str]) -> str:
            raise cr.CollectError("7zz x failed (2): boom")

        monkeypatch.setattr(cr, "_run", failing_run)
        with pytest.raises(cr.CollectError, match="boom"):
            cr.read_windows_exe(Path("x.exe"))

    def test_hdiutil_guarded_to_macos_and_never_called(self, monkeypatch: pytest.MonkeyPatch):
        monkeypatch.setattr(sys, "platform", "linux")
        monkeypatch.setattr(
            cr, "_run", lambda cmd: pytest.fail(f"hdiutil must not run off macOS: {cmd}")
        )
        with pytest.raises(cr.CollectError, match="hdiutil"):
            cr.read_macos_app(Path("x.dmg"))

    def test_a_missing_tool_is_a_failed_check_naming_the_platform(self, tmp_path: Path):
        def reader(_p):
            raise cr.CollectError("the installer check needs 7zz or 7z")

        with pytest.raises(cr.CollectError, match="windows-x64: the installer check needs 7zz"):
            _collect(tmp_path, readers=_readers(**{"windows-x64": reader}))


def _elf64_header(shoff: int, shentsize: int, shnum: int) -> bytes:
    head = bytearray(64)
    head[:4] = b"\x7fELF"
    head[4] = 2  # 64-bit
    head[5] = 1  # little-endian
    head[0x28:0x30] = shoff.to_bytes(8, "little")
    head[0x3A:0x3C] = shentsize.to_bytes(2, "little")
    head[0x3C:0x3E] = shnum.to_bytes(2, "little")
    return bytes(head)


class TestAppImageOffset:
    def test_offset_is_the_end_of_the_section_header_table(self, tmp_path: Path):
        image = tmp_path / "x.AppImage"
        image.write_bytes(_elf64_header(shoff=0x1F000, shentsize=64, shnum=29) + b"\0" * 100)
        assert cr._appimage_offset(image) == 0x1F000 + 64 * 29

    @pytest.mark.parametrize(
        "head",
        [b"not an elf" + b"\0" * 60, _elf64_header(1, 64, 1)[:4] + b"\x01\x01" + b"\0" * 58],
    )
    def test_non_elf64_is_refused(self, tmp_path: Path, head: bytes):
        image = tmp_path / "x.AppImage"
        image.write_bytes(head)
        with pytest.raises(cr.CollectError, match="not a 64-bit"):
            cr._appimage_offset(image)

    def test_read_appimage_extracts_desktop_and_metainfo_only(
        self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
    ):
        image = tmp_path / "x.AppImage"
        image.write_bytes(_elf64_header(0x100, 64, 2) + b"\0" * 100)
        monkeypatch.setattr(cr.shutil, "which", lambda n: f"/fake/{n}")
        seen: list[list[str]] = []

        def fake_run(cmd):
            seen.append(cmd)
            dest = Path(cmd[cmd.index("-d") + 1])
            (dest / "usr/share/metainfo").mkdir(parents=True)
            (dest / f"{PACKAGE_NAME}.desktop").write_text("[Desktop Entry]\n")
            (dest / "usr/share/metainfo/x.appdata.xml").write_text(_METAINFO)
            return ""

        monkeypatch.setattr(cr, "_run", fake_run)
        names, metainfo = cr.read_appimage(image)
        assert names == [f"{PACKAGE_NAME}.desktop"]
        assert 'release version="5.2.0"' in metainfo
        (cmd,) = seen
        assert cmd[cmd.index("-o") + 1] == str(0x100 + 64 * 2)
        assert cmd[-2:] == ["*.desktop", "usr/share/metainfo/*"]
