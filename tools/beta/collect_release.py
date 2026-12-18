#!/usr/bin/env python3
"""Collect the beta installers from CI runs, check each one, and prepare the draft release.

For the four runs' artifacts this tool downloads them (`gh run download`), checks that each file
holds the beta identity and a version that is not v0.0.0, checks that the macOS app is signed by
the expected team, hardened, notarized and stapled (no flag skips this), copies each to
`QGroundControl-QDrive-Beta-<version>-<platform>.<ext>` and writes `SHA256SUMS.txt`.
With `--draft-release` it prints the one `gh release create --draft` command. It never runs a
`gh release` command: the user runs the printed one.

Example:
    ./tools/beta/collect_release.py 5.2.0-beta.1 1111 2222 3333 4444 --draft-release

A failed check stops the script before any file is copied to the output folder.
"""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import json
import os
import plistlib
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

# Imported only for its side effect: it installs the CI error and debug hooks.
import _bootstrap as _bootstrap
from beta.beta_spec import BETA_SPEC, MACOS_TEAM_ID, PACKAGE_NAME, Replace
from beta.make_beta_branch import VERSION_PATTERN
from common.file_traversal import find_repo_root

if TYPE_CHECKING:
    from collections.abc import Callable, Sequence

SUMS_NAME = "SHA256SUMS.txt"
NOTES_FILE = "deploy/beta/INSTALL.md"
RELEASE_PREFIX = "QGroundControl-QDrive-Beta"
_ZERO_VERSION = re.compile(r"^v?0\.0\.0(?![0-9])")


def _upstream_package() -> str:
    """The upstream package id, read from the old text of BetaSpec entry I3 (one home)."""
    for entry in BETA_SPEC:
        if isinstance(entry, Replace) and entry.id == "I3":
            match = re.search(rb'"([^"]+)"', entry.old)
            if match:
                return match.group(1).decode()
    raise RuntimeError("BetaSpec entry I3 does not hold the upstream package id")


UPSTREAM_PACKAGE = _upstream_package()


class CollectError(Exception):
    """A refusal. The message names the platform or the check."""


@dataclass(frozen=True)
class Platform:
    key: str  # the platform part of the release file name
    ci_artifact: str  # GitHub artifact name: the workflow's `package-name`
    filename: str  # the file inside that artifact
    ext: str

    def release_name(self, version: str) -> str:
        return f"{RELEASE_PREFIX}-{version}-{self.key}.{self.ext}"


# The names are the workflows' upload steps: macos.yml, windows.yml, linux.yml and android.yml
# (`Attest and Upload`). Android's artifact name comes from the primary leg's ABI list.
PLATFORMS = (
    Platform("macos", "QGroundControl", "QGroundControl.dmg", "dmg"),
    Platform(
        "windows-x64", "QGroundControl-installer-AMD64", "QGroundControl-installer-AMD64.exe", "exe"
    ),
    Platform("linux-x86_64", "QGroundControl-x86_64", "QGroundControl-x86_64.AppImage", "AppImage"),
    Platform("android", "QGroundControl-linux-arm64-v8a-armeabi-v7a", "QGroundControl.apk", "apk"),
)


# --- Pure checks: take what an artifact holds, return a list of problems ------------------------


def check_version(version: str | None, where: str) -> list[str]:
    text = "" if version is None else str(version).strip()
    if not text:
        return [f"{where}: no version found"]
    if _ZERO_VERSION.match(text):
        return [f"{where}: version {version!r} is v0.0.0, a build that read no git tag"]
    return []


def check_macos_plist(data: bytes) -> list[str]:
    try:
        plist = plistlib.loads(data)
    except Exception as error:
        return [f"Info.plist does not parse: {error}"]
    problems: list[str] = []
    bundle_id = plist.get("CFBundleIdentifier")
    if bundle_id != PACKAGE_NAME:
        problems.append(f"CFBundleIdentifier is {bundle_id!r}, expected {PACKAGE_NAME!r}")
    for key in ("CFBundleShortVersionString", "CFBundleVersion"):
        problems += check_version(plist.get(key), key)
    return problems


@dataclass(frozen=True)
class MacosApp:
    """What the macOS readers found in the .dmg's app: the plist and the output of each tool.

    Each `(code, text)` pair is a tool's exit code and its output, standard error included.
    """

    plist: bytes
    verify: tuple[int, str]  # codesign --verify --deep --strict
    details: str  # codesign -dv --verbose=2
    entitlements: bytes  # codesign -d --entitlements - --xml, empty when the app has none
    spctl: tuple[int, str]  # spctl -a -vv
    stapler: tuple[int, str]  # xcrun stapler validate


_LIBRARY_VALIDATION = "com.apple.security.cs.disable-library-validation"


def check_macos_signature(app: MacosApp, team_id: str | None = None) -> list[str]:
    """Check the signature, the hardened runtime, the entitlement, notarization and the staple.

    Every refusal names its reason. The checks are independent, so a build with several faults
    lists each one.
    """
    problems: list[str] = []
    if team_id is None:
        team_id = MACOS_TEAM_ID
    if not team_id:
        problems.append(
            "no expected Team ID: MACOS_TEAM_ID in tools/beta/beta_spec.py is empty; set it to the Developer ID Team ID"
        )
    code, text = app.verify
    if code != 0:
        problems.append(f"codesign --verify --deep --strict failed ({code}): {text.strip()}")
    adhoc = "Signature=adhoc" in app.details or bool(
        re.search(r"flags=0x[0-9a-f]+\([^)]*\badhoc\b", app.details)
    )
    if adhoc:
        problems.append("ad-hoc signature: the app is not signed with a Developer ID")
    else:
        authorities = re.findall(r"^Authority=(.*)$", app.details, re.MULTILINE)
        if not authorities or not authorities[0].startswith("Developer ID Application:"):
            problems.append(
                f"signing authority is {authorities[0] if authorities else None!r}, "
                "not a Developer ID Application"
            )
        team = re.search(r"^TeamIdentifier=(.*)$", app.details, re.MULTILINE)
        found = team.group(1).strip() if team else None
        if team_id and found != team_id:
            problems.append(f"wrong team: signed by {found!r}, expected {team_id!r}")
    flags = re.search(r"flags=0x[0-9a-f]+\(([^)]*)\)", app.details)
    if not flags or "runtime" not in flags.group(1).split(","):
        problems.append("no hardened runtime flag (`runtime`) in the code signature")
    if not _has_library_validation_entitlement(app.entitlements):
        problems.append(f"no entitlement {_LIBRARY_VALIDATION} set to true")
    code, text = app.spctl
    if code != 0 or "source=Notarized Developer ID" not in text:
        problems.append(f"not notarized: spctl -a -vv says {' '.join(text.split())!r} ({code})")
    code, text = app.stapler
    if code != 0:
        problems.append(f"not stapled: stapler validate failed ({code}): {' '.join(text.split())}")
    return problems


def _has_library_validation_entitlement(blob: bytes) -> bool:
    if not blob.strip():
        return False
    try:
        entitlements = plistlib.loads(blob)
    except Exception:
        return False
    return isinstance(entitlements, dict) and entitlements.get(_LIBRARY_VALIDATION) is True


def check_android_badging(text: str) -> list[str]:
    """Check the `package:` line of `aapt2 dump badging` output."""
    match = re.search(r"^package: name='([^']*)'.*?versionName='([^']*)'", text, re.MULTILINE)
    if not match:
        return ["no `package:` line with a name and versionName in the APK manifest"]
    problems: list[str] = []
    if match.group(1) != PACKAGE_NAME:
        problems.append(f"APK package is {match.group(1)!r}, expected {PACKAGE_NAME!r}")
    return problems + check_version(match.group(2), "APK versionName")


def check_appimage(names: Sequence[str], metainfo: str) -> list[str]:
    """Check the desktop-file names found in the AppImage and its metainfo text for the version."""
    problems: list[str] = []
    if f"{PACKAGE_NAME}.desktop" not in names:
        problems.append(f"no desktop file {PACKAGE_NAME}.desktop (found: {sorted(names)})")
    if f"{UPSTREAM_PACKAGE}.desktop" in names:
        problems.append(f"desktop file {UPSTREAM_PACKAGE}.desktop is the upstream one")
    match = re.search(r'<release\s+version="([^"]*)"', metainfo)
    return problems + check_version(match.group(1) if match else None, "AppImage metainfo release")


def check_windows_exe(exe: bytes) -> list[str]:
    """Check the `assemblyIdentity` element of the manifest embedded in bin/QGroundControl.exe.

    It holds the package id (the beta one is set through QGC_PACKAGE_NAME) and the project version.
    7-Zip 26.05 finds no `[NSIS].nsi` in the NSIS-3 Unicode installer, so the installer script and
    its uninstall key are not read here. QP3 checks both uninstall entries in the registry after a
    real install.
    """
    match = re.search(rb"<assemblyIdentity\b[^>]*>", exe)
    if not match:
        return ["QGroundControl.exe holds no assemblyIdentity manifest element"]
    element = match.group().decode("utf-8", errors="replace")
    name = re.search(r'\bname="([^"]*)"', element)
    version = re.search(r'\bversion="([^"]*)"', element)
    problems: list[str] = []
    if not name or name.group(1) != PACKAGE_NAME:
        found = name.group(1) if name else None
        problems.append(f"QGroundControl.exe manifest name is {found!r}, expected {PACKAGE_NAME!r}")
    return problems + check_version(
        version.group(1) if version else None, "QGroundControl.exe manifest version"
    )


# --- Readers: pull the facts out of a real file. Tests replace them with fixtures ----------------


def _run(cmd: list[str], timeout: int | None = None) -> str:
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, check=False, timeout=timeout)
    except OSError as error:
        raise CollectError(f"{cmd[0]} could not run: {error}") from error
    except subprocess.TimeoutExpired as error:
        raise CollectError(f"{shlex.join(cmd[:2])} timed out after {timeout} seconds") from error
    if result.returncode != 0:
        raise CollectError(
            f"{shlex.join(cmd)} failed ({result.returncode}): {result.stderr.strip()}"
        )
    return result.stdout


_TOOL_TIMEOUT = 120  # seconds, for each codesign, spctl and stapler call


def _run_status(cmd: list[str]) -> tuple[int, str]:
    """Run a tool that may fail meaningfully. Return its exit code and its output, both streams."""
    try:
        result = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            check=False,
            stdin=subprocess.DEVNULL,
            timeout=_TOOL_TIMEOUT,
        )
    except OSError as error:
        raise CollectError(f"{cmd[0]} could not run: {error}") from error
    except subprocess.TimeoutExpired as error:
        raise CollectError(f"{cmd[0]} timed out after {_TOOL_TIMEOUT} seconds") from error
    return result.returncode, result.stdout + result.stderr


def _detach(mount: str) -> None:
    """Best effort: a failed detach must not replace the check's own result."""
    try:
        result = subprocess.run(
            ["hdiutil", "detach", "-force", mount],
            capture_output=True,
            check=False,
            timeout=_TOOL_TIMEOUT,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        print(f"warning: hdiutil detach of {mount} failed: {error}", file=sys.stderr)
        return
    if result.returncode != 0:
        print(f"warning: hdiutil detach of {mount} exited {result.returncode}", file=sys.stderr)


def read_macos_app(dmg: Path) -> MacosApp:
    """Mount the .dmg read-only and read the bundle's plist and signing facts. Always detach."""
    if sys.platform != "darwin":
        raise CollectError("the macOS check needs hdiutil, so it runs on a Mac")
    mount = tempfile.mkdtemp()
    try:
        try:
            _run(
                [
                    "hdiutil",
                    "attach",
                    "-nobrowse",
                    "-readonly",
                    "-noverify",
                    "-mountpoint",
                    mount,
                    str(dmg),
                ],
                timeout=_TOOL_TIMEOUT,
            )
        except CollectError:
            _detach(mount)  # a failed attach may have mounted part of the image
            raise
        apps = sorted(Path(mount).glob("*.app"))
        if len(apps) != 1:
            raise CollectError(f"{dmg.name} holds {len(apps)} app bundles, expected 1")
        app = str(apps[0])
        try:
            entitlements = subprocess.run(
                ["codesign", "-d", "--entitlements", "-", "--xml", app],
                capture_output=True,
                check=False,
                stdin=subprocess.DEVNULL,
                timeout=_TOOL_TIMEOUT,
            ).stdout
        except OSError as error:
            raise CollectError(f"codesign could not run: {error}") from error
        except subprocess.TimeoutExpired as error:
            raise CollectError(f"codesign timed out after {_TOOL_TIMEOUT} seconds") from error
        return MacosApp(
            plist=(apps[0] / "Contents" / "Info.plist").read_bytes(),
            verify=_run_status(["codesign", "--verify", "--deep", "--strict", app]),
            details=_run_status(["codesign", "-dv", "--verbose=2", app])[1],
            entitlements=entitlements,
            spctl=_run_status(["spctl", "-a", "-vv", app]),
            stapler=_run_status(["xcrun", "stapler", "validate", app]),
        )
    finally:
        _detach(mount)
        with contextlib.suppress(OSError):
            os.rmdir(mount)  # never rmtree: a mount that stayed attached holds the image


def _aapt2() -> str:
    found = shutil.which("aapt2")
    if found:
        return found
    for env in ("ANDROID_SDK_ROOT", "ANDROID_HOME"):
        root = os.environ.get(env)
        if root:
            tools = sorted(Path(root).glob("build-tools/*/aapt2"))
            if tools:
                return str(tools[-1])
    raise CollectError("the APK check needs aapt2: put it on PATH or set ANDROID_SDK_ROOT")


def read_android_badging(apk: Path) -> str:
    return _run([_aapt2(), "dump", "badging", str(apk)])


def _appimage_offset(path: Path) -> int:
    """The squashfs starts where the ELF runtime ends: the end of its section header table."""
    with path.open("rb") as f:
        head = f.read(64)
    if head[:4] != b"\x7fELF" or head[4] != 2 or head[5] != 1:
        raise CollectError(f"{path.name} is not a 64-bit little-endian ELF")
    shoff = int.from_bytes(head[0x28:0x30], "little")
    shentsize = int.from_bytes(head[0x3A:0x3C], "little")
    shnum = int.from_bytes(head[0x3C:0x3E], "little")
    return shoff + shentsize * shnum


def read_appimage(appimage: Path) -> tuple[list[str], str]:
    """Return the desktop-file names and the metainfo text inside the AppImage.

    The metainfo file installs to usr/share/metainfo (cmake/install/Install.cmake:215-217).
    """
    unsquashfs = shutil.which("unsquashfs")
    if not unsquashfs:
        raise CollectError("the AppImage check needs unsquashfs (squashfs-tools)")
    with tempfile.TemporaryDirectory() as out:
        dest = Path(out) / "x"
        _run([unsquashfs, "-no-progress", "-o", str(_appimage_offset(appimage)), "-d", str(dest), str(appimage), "*.desktop", "usr/share/metainfo/*"])  # fmt: skip
        names = [p.name for p in dest.rglob("*.desktop")]
        metainfo = "".join(p.read_text(errors="replace") for p in dest.rglob("*.xml"))
        return names, metainfo


def read_windows_exe(installer: Path) -> bytes:
    """Return bin/QGroundControl.exe, extracted from the NSIS installer with 7-Zip."""
    sevenzip = shutil.which("7zz") or shutil.which("7z")
    if not sevenzip:
        raise CollectError("the installer check needs 7zz or 7z")
    with tempfile.TemporaryDirectory() as out:
        _run([sevenzip, "x", "-y", f"-o{out}", str(installer), "bin/QGroundControl.exe"])
        exe = Path(out) / "bin" / "QGroundControl.exe"
        if not exe.is_file():
            raise CollectError(f"7-Zip found no bin/QGroundControl.exe in {installer.name}")
        return exe.read_bytes()


def check_artifact(
    platform: Platform, path: Path, readers: dict[str, Callable] | None = None
) -> list[str]:
    """Run the identity and version checks for one platform's file."""
    r = readers or {}
    try:
        if platform.key == "macos":
            app = r.get("macos", read_macos_app)(path)
            return check_macos_plist(app.plist) + check_macos_signature(app)
        if platform.key == "android":
            return check_android_badging(r.get("android", read_android_badging)(path))
        if platform.key == "linux-x86_64":
            names, metainfo = r.get("linux-x86_64", read_appimage)(path)
            return check_appimage(names, metainfo)
        return check_windows_exe(r.get("windows-x64", read_windows_exe)(path))
    except (CollectError, OSError) as error:
        return [str(error)]


# --- Download, collect, print --------------------------------------------------------------------


def gh_download(run_id: str, dest: Path, repo: str | None) -> None:
    """Download the wanted artifacts of one run. The only place `gh` runs."""
    cmd = ["gh", "run", "download", run_id, "--dir", str(dest)]
    if repo:
        cmd += ["--repo", repo]
    for platform in PLATFORMS:
        cmd += ["--pattern", platform.ci_artifact]
    _run(cmd)


def gh_run_info(run_id: str, repo: str | None) -> dict:
    """The branch and commit a run built. The only other place `gh` runs."""
    cmd = ["gh", "run", "view", run_id, "--json", "headBranch,headSha"]
    if repo:
        cmd += ["--repo", repo]
    try:
        info = json.loads(_run(cmd))
    except json.JSONDecodeError as error:
        raise CollectError(f"gh run view {run_id} printed no JSON: {error}") from error
    return info if isinstance(info, dict) else {}


def _find(work: Path, platform: Platform) -> Path | None:
    hits = sorted(p for p in work.rglob(platform.filename) if p.is_file())
    if len(hits) > 1:
        raise CollectError(
            f"{platform.key}: {len(hits)} copies of {platform.filename} in the runs: {[str(h) for h in hits]}"
        )
    return hits[0] if hits else None


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def collect(
    version: str,
    run_ids: Sequence[str],
    out_dir: Path,
    *,
    repo: str | None = None,
    download: Callable[[str, Path, str | None], None] | None = None,
    run_info: Callable[[str, str | None], dict] | None = None,
    readers: dict[str, Callable] | None = None,
    out: Callable[[str], None] = print,
) -> list[Path]:
    """Download, check and rename. Return the files written, the sums file last."""
    download = download or gh_download
    run_info = run_info or gh_run_info
    if not VERSION_PATTERN.match(version):
        raise CollectError(f"version {version!r} is not <X.Y.Z>-beta.<N>")
    if not run_ids:
        raise CollectError("name at least one run id")
    if len(set(run_ids)) != len(run_ids):
        raise CollectError(f"a run id is named twice: {list(run_ids)}")
    for run_id in run_ids:
        try:
            info = run_info(run_id, repo)
        except CollectError as error:
            raise CollectError(f"run {run_id}: {error}") from error
        if info.get("headBranch") != f"beta/{version}":
            raise CollectError(
                f"run {run_id} built {info.get('headBranch')!r}, expected 'beta/{version}'"
            )
        out(f"run {run_id}: beta/{version} at {info.get('headSha')}")
    with tempfile.TemporaryDirectory(prefix="beta-collect-") as scratch:
        work = Path(scratch)
        for run_id in run_ids:
            (work / run_id).mkdir()
            try:
                download(run_id, work / run_id, repo)
            except CollectError as error:
                raise CollectError(f"run {run_id}: {error}") from error
        found: dict[str, Path] = {}
        missing = []
        for platform in PLATFORMS:
            path = _find(work, platform)
            if path is None:
                missing.append(f"{platform.key} ({platform.filename})")
            else:
                found[platform.key] = path
        if missing:
            raise CollectError(f"missing platform: {', '.join(missing)}")
        failures = []
        for platform in PLATFORMS:
            problems = check_artifact(platform, found[platform.key], readers)
            for problem in problems:
                failures.append(f"{platform.key}: {problem}")
            if not problems:
                out(f"checked {platform.key}: {platform.filename}")
        if failures:
            raise CollectError("failed checks:\n  " + "\n  ".join(failures))
        out_dir.mkdir(parents=True, exist_ok=True)
        written = []
        lines = []
        for platform in PLATFORMS:
            target = out_dir / platform.release_name(version)
            shutil.copyfile(found[platform.key], target)
            lines.append(f"{_sha256(target)}  {target.name}")
            written.append(target)
        sums = out_dir / SUMS_NAME
        sums.write_text("\n".join(lines) + "\n")
        return [*written, sums]


def draft_command(version: str, files: Sequence[Path], repo: str | None, repo_root: Path) -> str:
    """The `gh release create` command to print. Nothing here runs it.

    Every path is absolute, so the user can run the command from any folder.
    """
    cmd = [
        "gh", "release", "create", f"v{version}", "--draft", "--prerelease",
        "--target", f"beta/{version}",
        "--title", f"QGroundControl QDrive Beta {version}",
        "--notes-file", str(repo_root / NOTES_FILE),
    ]  # fmt: skip
    if repo:
        cmd += ["--repo", repo]
    cmd += [str(Path(f).resolve()) for f in files]
    return shlex.join(cmd)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Collect and check the beta installers.")
    parser.add_argument("version", help="<X.Y.Z>-beta.<N>")
    parser.add_argument(
        "run_ids", nargs="+", metavar="run-id", help="the workflow runs holding the four installers"
    )
    parser.add_argument(
        "--out", type=Path, help="output folder (default build/beta-release/<version>)"
    )
    parser.add_argument("--repo", help="OWNER/NAME of the fork, passed to gh")
    parser.add_argument(
        "--draft-release", action="store_true", help="print the gh release create command"
    )
    args = parser.parse_args(argv)
    out_dir = args.out or find_repo_root() / "build" / "beta-release" / args.version
    try:
        files = collect(args.version, args.run_ids, out_dir, repo=args.repo)
    except (CollectError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(f"wrote {len(files)} files to {out_dir}")
    if args.draft_release:
        print(draft_command(args.version, files, args.repo, find_repo_root()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
