"""BetaSpec: the declared edits that turn a mainline tree into a beta tree.

`make_beta_branch.py` applies these in order and makes one commit. Each entry is one file and
one exact byte replacement, or one file copy. A fix for a wrong beta branch is a fix here.

A replacement's new text may hold `@BETA_VERSION@`; the cut fills it with the version it cuts.

Every replacement states how many times its old text must appear. Entries work on bytes, so a
CRLF file keeps its line endings and an `old` that spans a line break must carry the `\\r\\n`.

Entries that touch CI's own checks (`verify-installer.ps1`, `verify_executable.py`,
`android.yml`) move the checked identity to the beta one. None of them removes or loosens a check.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import PurePosixPath

ORG_NAME = "QGC-QDrive-Beta"
ORG_DOMAIN = "jackhurley303.github.io"
PACKAGE_NAME = "io.github.jackhurley303.qgroundcontrol.beta"
# Windows install folder, registry key and display name; also the macOS bundle and volume name.
DISPLAY_NAME = "QGroundControl QDrive Beta"
# The Apple Team ID the beta's macOS app must be signed by. It is public: every signed app shows it.
MACOS_TEAM_ID = "QWT4A27SLK"


@dataclass(frozen=True)
class Replace:
    """Replace `old` with `new` in one file; `old` must appear exactly `count` times."""

    id: str
    path: str
    old: bytes
    new: bytes
    count: int = 1

    def __post_init__(self) -> None:
        _check_path(self.id, self.path)
        if not self.old:
            raise ValueError(f"{self.id}: old text is empty")
        if self.old == self.new:
            raise ValueError(f"{self.id}: new text equals old text")
        if self.count < 1:
            raise ValueError(f"{self.id}: count must be at least 1")


@dataclass(frozen=True)
class Copy:
    """Copy file `src` over `dest`, both paths inside the tree. The copy must change `dest`."""

    id: str
    src: str
    dest: str

    def __post_init__(self) -> None:
        _check_path(self.id, self.src)
        _check_path(self.id, self.dest)
        if self.src == self.dest:
            raise ValueError(f"{self.id}: src and dest are the same path")


Entry = Replace | Copy


def _check_path(entry_id: str, path: str) -> None:
    posix = PurePosixPath(path)
    if posix.is_absolute() or ".." in posix.parts or not posix.parts:
        raise ValueError(f"{entry_id}: {path!r} must be a relative path inside the tree")


def _r(id: str, path: str, old: str, new: str, count: int = 1) -> Replace:
    return Replace(id, path, old.encode(), new.encode(), count)


_CPACK_COMMON = "cmake/install/CPack/CreateCPackCommon.cmake"
_NSIS = "cmake/install/CPack/CreateCPackNSIS.cmake"
_CUSTOM_OPTIONS = "cmake/CustomOptions.cmake"
_DMG = "cmake/install/CreateMacDMG.cmake"
_VERIFY_INSTALLER = "deploy/windows/verify-installer.ps1"
_ANDROID_YML = ".github/workflows/android.yml"
_ICON_DIR = "tools/beta/icons"
_CORE_PLUGIN = "src/API/QGCCorePlugin.h"
_VERSION_CHECK = "src/Utilities/QGCVersionCheck.cc"
_VERSION_CHECK_TEST = "test/Utilities/QGCVersionCheckTest.cc"
# The beta's one-line version file lives on its own branch; the download address is the releases page.
BETA_VERSION_FILE_URL = (
    "https://raw.githubusercontent.com/jackhurley303/qgroundcontrol/beta-channel/latest-version.txt"
)
BETA_DOWNLOAD_URL = "https://github.com/jackhurley303/qgroundcontrol/releases"
# The beta's orange plate, in the Android adaptive icon background. `make_icons.py` derives the
# same colour from the mainline purple; a test keeps the two equal.
ICON_BACKGROUND_PURPLE = "#4B2C6D"
ICON_BACKGROUND_ORANGE = "#DF8540"

_DMG_COPY = 'file(COPY "${QGC_STAGING_BUNDLE_PATH}" DESTINATION "${QGC_DMG_PATH}")'

# The decode step runs on the legs that sign the APK: the ones the debug-keystore step below
# skips. It goes before that step. On such a leg an empty key secret fails the leg, because a beta
# APK has one fixed key. The other legs keep the debug key and never decode.
_ANDROID_DECODE_STEP = """\
      - name: Decode beta keystore
        if: ${{ env.QT_ANDROID_KEYSTORE_STORE_PASS != '' && matrix.primary }}
        shell: bash
        env:
          BETA_ANDROID_KEYSTORE_B64: ${{ secrets.BETA_ANDROID_KEYSTORE_B64 }}
        run: |
          if [ -z "${BETA_ANDROID_KEYSTORE_B64}" ]; then
            echo "::error::Repository secret BETA_ANDROID_KEYSTORE_B64 is not set"
            exit 1
          fi
          printf '%s' "${BETA_ANDROID_KEYSTORE_B64}" | base64 --decode > "${QT_ANDROID_KEYSTORE_PATH}"

"""
_ANDROID_DEBUG_STEP = "      - name: Create Debug Keystore\n"

BETA_SPEC: tuple[Entry, ...] = (
    # Identity values: settings file, app-data folder and package id.
    _r(
        "I1",
        _CUSTOM_OPTIONS,
        'set(QGC_ORG_NAME\n    "QGroundControl"\n',
        f'set(QGC_ORG_NAME\n    "{ORG_NAME}"\n',
    ),
    _r(
        "I2",
        _CUSTOM_OPTIONS,
        'set(QGC_ORG_DOMAIN\n    "qgroundcontrol.com"\n',
        f'set(QGC_ORG_DOMAIN\n    "{ORG_DOMAIN}"\n',
    ),
    _r(
        "I3",
        _CUSTOM_OPTIONS,
        'set(QGC_PACKAGE_NAME\n    "org.mavlink.qgroundcontrol"\n',
        f'set(QGC_PACKAGE_NAME\n    "{PACKAGE_NAME}"\n',
    ),
    # Windows installer: install folder, registry keys and display name.
    _r(
        "W1",
        _CPACK_COMMON,
        'set(CPACK_PACKAGE_INSTALL_DIRECTORY "${CMAKE_PROJECT_NAME}")',
        f'set(CPACK_PACKAGE_INSTALL_DIRECTORY "{DISPLAY_NAME}")',
    ),
    _r(
        "W2",
        _NSIS,
        'set(CPACK_PACKAGE_INSTALL_REGISTRY_KEY "${CMAKE_PROJECT_NAME}")',
        f'set(CPACK_PACKAGE_INSTALL_REGISTRY_KEY "{DISPLAY_NAME}")',
    ),
    _r(
        "W3",
        _NSIS,
        'set(CPACK_NSIS_DISPLAY_NAME "${CMAKE_PROJECT_NAME}")',
        f'set(CPACK_NSIS_DISPLAY_NAME "{DISPLAY_NAME}")',
    ),
    _r(
        "W4",
        _NSIS,
        'set(CPACK_NSIS_PACKAGE_NAME "${CMAKE_PROJECT_NAME} ${CMAKE_SYSTEM_PROCESSOR} ${CMAKE_PROJECT_VERSION}")',
        f'set(CPACK_NSIS_PACKAGE_NAME "{DISPLAY_NAME} ${{CMAKE_SYSTEM_PROCESSOR}} ${{CMAKE_PROJECT_VERSION}}")',
    ),
    _r(
        "W5",
        _NSIS,
        "Uninstall\\@CMAKE_PROJECT_NAME@",
        "Uninstall\\@CPACK_PACKAGE_INSTALL_REGISTRY_KEY@",
        count=9,
    ),
    _r(
        "W6",
        _NSIS,
        '"Software\\@QGC_ORG_NAME@\\@CMAKE_PROJECT_NAME@"',
        '"Software\\@QGC_ORG_NAME@\\@CPACK_PACKAGE_INSTALL_REGISTRY_KEY@"',
    ),
    # Start menu shortcuts carry the beta's name. Their target keeps the executable's name.
    _r(
        "W9",
        _NSIS,
        '\\@CMAKE_PROJECT_NAME@.lnk"',
        f'\\{DISPLAY_NAME}.lnk"',
        count=2,
    ),
    _r(
        "W10",
        _NSIS,
        '\\@CMAKE_PROJECT_NAME@ (GPU Safe Mode).lnk"',
        f'\\{DISPLAY_NAME} (GPU Safe Mode).lnk"',
        count=3,
    ),
    # CI's Windows installer check (CRLF file) reads the beta's folder and uninstall key.
    _r(
        "W7",
        _VERIFY_INSTALLER,
        '$settingsDir = Join-Path $settingsRoot "QGroundControl"',
        f'$settingsDir = Join-Path $settingsRoot "{ORG_NAME}"',
    ),
    _r(
        "W8",
        _VERIFY_INSTALLER,
        'CurrentVersion\\Uninstall\\QGroundControl"',
        f'CurrentVersion\\Uninstall\\{DISPLAY_NAME}"',
    ),
    _r(
        "W11",
        _VERIFY_INSTALLER,
        '"QGroundControl.lnk"',
        f'"{DISPLAY_NAME}.lnk"',
    ),
    _r(
        "W12",
        _VERIFY_INSTALLER,
        '"QGroundControl (GPU Safe Mode).lnk"',
        f'"{DISPLAY_NAME} (GPU Safe Mode).lnk"',
    ),
    # macOS: the bundle inside the .dmg is renamed. The .dmg file keeps its name.
    _r(
        "M1a",
        _DMG,
        _DMG_COPY,
        _DMG_COPY
        + "\ncmake_path(GET QGC_STAGING_BUNDLE_PATH FILENAME _qgc_staging_bundle_name)"
        + '\nfile(RENAME "${QGC_DMG_PATH}/${_qgc_staging_bundle_name}"'
        + f' "${{QGC_DMG_PATH}}/{DISPLAY_NAME}.app")',
    ),
    _r(
        "M1b",
        _DMG,
        'set(QGC_TARGET_APP_BUNDLE "${QGC_TARGET_APP_NAME}.app")',
        f'set(QGC_TARGET_APP_BUNDLE "{DISPLAY_NAME}.app")',
    ),
    _r(
        "M1c",
        _DMG,
        '--volname "${QGC_TARGET_APP_NAME}"',
        f'--volname "{DISPLAY_NAME}"',
    ),
    # CI's DMG check finds the executable by the bundle's name; the executable keeps its name.
    _r(
        "M2",
        "tools/ci/packaging/verify_executable.py",
        'bundles[0] / "Contents" / "MacOS" / bundles[0].stem',
        'bundles[0] / "Contents" / "MacOS" / "QGroundControl"',
    ),
    # The library audit in the same check finds the executable the same way.
    _r(
        "M4",
        "tools/ci/packaging/macho_bundle_audit.py",
        'bundle / "Contents" / "MacOS" / bundle.stem',
        'bundle / "Contents" / "MacOS" / "QGroundControl"',
    ),
    _r(
        "M3",
        "cmake/platform/Apple.cmake",
        'MACOSX_BUNDLE_BUNDLE_NAME "${CMAKE_PROJECT_NAME}"',
        f'MACOSX_BUNDLE_BUNDLE_NAME "{DISPLAY_NAME}"',
    ),
    # Android: app label, the emulator test's package, and the one fixed signing key.
    _r(
        "A1",
        "cmake/platform/Android.cmake",
        'QT_ANDROID_APP_NAME "${CMAKE_PROJECT_NAME}"',
        f'QT_ANDROID_APP_NAME "{DISPLAY_NAME}"',
    ),
    _r(
        "A2",
        _ANDROID_YML,
        "          package: org.mavlink.qgroundcontrol\n",
        f"          package: {PACKAGE_NAME}\n",
    ),
    _r(
        "K1",
        _ANDROID_YML,
        _ANDROID_DEBUG_STEP,
        _ANDROID_DECODE_STEP + _ANDROID_DEBUG_STEP,
    ),
    _r(
        "K2",
        _ANDROID_YML,
        "secrets.ANDROID_KEYSTORE_PASSWORD",
        "secrets.BETA_ANDROID_KEYSTORE_PASSWORD",
        count=2,
    ),
    _r(
        "A3",
        _ANDROID_YML,
        "          packageName: org.mavlink.qgroundcontrol\n",
        f"          packageName: {PACKAGE_NAME}\n",
    ),
    # Two beta builds may run at once: the RunGuard key gains the organization name.
    _r(
        "R1",
        "src/Utilities/Platform/Platform.cc",
        'QStringLiteral("%1 RunGuardKey").arg(QLatin1String(QGC_APP_NAME))',
        'QStringLiteral("%1 %2 RunGuardKey").arg(QLatin1String(QGC_ORG_NAME), QLatin1String(QGC_APP_NAME))',
    ),
    # The footer names the beta and its number. The `git describe` line under it stays.
    _r(
        "F1",
        "src/Toolbar/SelectViewDropdown.qml",
        'text: qsTr("%1 Version").arg(QGroundControl.appName)',
        f'text: qsTr("{DISPLAY_NAME} @BETA_VERSION@")',
    ),
    # The update notice. A beta is a daily build, so `start()` loses its `QGC_DAILY_BUILD` guard.
    # `QGC_STABLE_BUILD` stays off because it would rename the settings file.
    _r(
        "N1a",
        "src/QGCApplication.cc",
        "#ifndef QGC_DAILY_BUILD\n    QGCVersionCheck::instance()->start();\n#endif\n",
        "    QGCVersionCheck::instance()->start();\n",
    ),
    _r(
        "N1b",
        _CORE_PLUGIN,
        '"https://s3-us-west-2.amazonaws.com/qgroundcontrol/latest/QGC.version.txt"',
        f'"{BETA_VERSION_FILE_URL}"',
    ),
    _r(
        "N1c",
        _CORE_PLUGIN,
        'stableDownloadUrl() const { return QStringLiteral("https://qgroundcontrol.com"); }',
        f'stableDownloadUrl() const {{ return QStringLiteral("{BETA_DOWNLOAD_URL}"); }}',
    ),
    # The parser reads `-beta.<N>` as a fourth number, so beta.3 is newer than beta.2.
    _r(
        "N1d",
        _VERSION_CHECK,
        r'QStringLiteral("^v(\\d+)\\.(\\d+)\\.(\\d+)")',
        r'QStringLiteral("^v(\\d+)\\.(\\d+)\\.(\\d+)(?:-beta\\.(\\d+))?")',
    ),
    _r(
        "N1e",
        _VERSION_CHECK,
        "    return QVersionNumber(match.captured(1).toInt(), match.captured(2).toInt(), match.captured(3).toInt());\n",
        "    // A release sorts above its own betas: a bare version takes a fourth segment no beta number reaches.\n"
        "    constexpr int kReleaseSegment = 0x7fffffff;\n"
        "    const QString betaNumber = match.captured(4);\n"
        "    return QVersionNumber({match.captured(1).toInt(), match.captured(2).toInt(), match.captured(3).toInt(),\n"
        "                           betaNumber.isEmpty() ? kReleaseSegment : betaNumber.toInt()});\n",
    ),
    # The app's own version is the cut's version. `QGC_APP_VERSION_STR` stays the `git describe` text.
    _r(
        "N1f",
        _VERSION_CHECK,
        "QCoreApplication::applicationVersion()",
        'QStringLiteral("v@BETA_VERSION@")',
        count=2,
    ),
    _r(
        "N1g",
        _VERSION_CHECK,
        "arg(QCoreApplication::applicationName(), url)",
        f'arg(QStringLiteral("{DISPLAY_NAME}"), url)',
    ),
    # Beta rows for the existing tests. `FirmwarePlugin.cc` calls `shouldNotify` too, so the old rows stay.
    _r(
        "N1h",
        _VERSION_CHECK_TEST,
        'QTest::newRow("empty latest") << "v5.1.2" << "" << false;\n',
        'QTest::newRow("empty latest") << "v5.1.2" << "" << false;\n'
        '    QTest::newRow("beta newer") << "v5.2.0-beta.2" << "v5.2.0-beta.3" << true;\n'
        '    QTest::newRow("beta numeric not lexical") << "v5.2.0-beta.9" << "v5.2.0-beta.10" << true;\n'
        '    QTest::newRow("beta equal") << "v5.2.0-beta.2" << "v5.2.0-beta.2" << false;\n'
        '    QTest::newRow("beta older") << "v5.2.0-beta.3" << "v5.2.0-beta.2" << false;\n'
        '    QTest::newRow("beta then next patch") << "v5.2.0-beta.3" << "v5.2.1" << true;\n'
        '    QTest::newRow("beta to its release") << "v5.2.0-beta.3" << "v5.2.0" << true;\n'
        '    QTest::newRow("release to its beta") << "v5.2.0" << "v5.2.0-beta.3" << false;\n'
        '    QTest::newRow("next beta to older release") << "v5.2.1-beta.1" << "v5.2.0" << false;\n'
        '    QTest::newRow("release to next beta") << "v5.2.0" << "v5.2.1-beta.1" << true;\n'
        '    QTest::newRow("beta unreadable file") << "v5.2.0-beta.2" << "<html>404</html>" << false;\n'
        '    QTest::newRow("beta empty file") << "v5.2.0-beta.2" << "" << false;\n',
    ),
    _r(
        "N1i",
        _VERSION_CHECK_TEST,
        'QTest::newRow("unparseable latest") << "junk" << "" << false;\n',
        'QTest::newRow("unparseable latest") << "junk" << "" << false;\n'
        '    QTest::newRow("beta never notified") << "v5.2.0-beta.3" << "" << true;\n'
        '    QTest::newRow("beta newer than notified") << "v5.2.0-beta.3" << "v5.2.0-beta.2" << true;\n'
        '    QTest::newRow("beta numeric not lexical") << "v5.2.0-beta.10" << "v5.2.0-beta.9" << true;\n'
        '    QTest::newRow("release after notified beta") << "v5.2.0" << "v5.2.0-beta.3" << true;\n'
        '    QTest::newRow("beta after notified release") << "v5.2.0-beta.3" << "v5.2.0" << false;\n'
        '    QTest::newRow("beta already notified") << "v5.2.0-beta.3" << "v5.2.0-beta.3" << false;\n'
        '    QTest::newRow("beta unreadable file") << "<html>404</html>" << "v5.2.0-beta.2" << false;\n',
    ),
    # Icons: the purple plate turns orange. Variants come from `tools/beta/make_icons.py`.
    Copy("C1", f"{_ICON_DIR}/WindowsQGC.ico", "deploy/windows/WindowsQGC.ico"),
    Copy("C2", f"{_ICON_DIR}/qgroundcontrol.ico", "resources/icons/qgroundcontrol.ico"),
    Copy("C3", f"{_ICON_DIR}/qgroundcontrol.icns", "deploy/macos/qgroundcontrol.icns"),
    Copy("C4", f"{_ICON_DIR}/QGroundControl_256.png", "deploy/linux/QGroundControl_256.png"),
    Copy("C5", f"{_ICON_DIR}/QGroundControl.svg", "deploy/linux/QGroundControl.svg"),
    _r(
        "C6",
        "android/res/values/ic_launcher_colors.xml",
        f">{ICON_BACKGROUND_PURPLE}<",
        f">{ICON_BACKGROUND_ORANGE}<",
    ),
)
