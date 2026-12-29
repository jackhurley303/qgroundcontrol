#!/usr/bin/env python3
"""Derive a reproducible upstream PR branch from the fork mainline.

The fork mainline (`plugin-infrastructure-with-qdrive`) carries everything and never
regresses; PR branches sent upstream are cut from `upstream/master` and regenerated
from mainline path-by-path, never hand-maintained in parallel. This script is the single
harness behind every such derivation — each PR is a `PRSpec` (include paths pulled
wholesale from mainline, a doc-content patch, and delete paths removed after) rather than
its own bespoke script.

Examples:
    ./tools/derive_pr_branch.py plugin-sdk
    ./tools/derive_pr_branch.py plugin-sdk --verify-only
    ./tools/derive_pr_branch.py plugin-sdk --mainline auto/pr-fix-2026-01-14
"""

from __future__ import annotations

import argparse
import re
import sys
import textwrap
from dataclasses import dataclass, field, replace
from pathlib import Path

import _bootstrap as _bootstrap
from common.file_traversal import find_repo_root
from common.git import run_git
from common.logging import log_error, log_info, log_ok
from common.proc import run_captured

# .github/CONTRIBUTING.md requires Conventional Commits on every commit in a PR, and
# .github/workflows/pr-checks.yml lints the PR *title* to the same grammar. That binds
# whatever the fork submits, and every PR is derived here — so declaring the subjects in the
# spec is what discharges the requirement, rather than anyone remembering it at commit time.
# Commits that stay on mainline are not in a PR and are deliberately unconstrained.
CONVENTIONAL_SUBJECT = re.compile(
    r"^(feat|fix|perf|revert|docs|style|chore|refactor|test|build|ci)(\([^)]*\))?!?: .+"
)

# .github/workflows/pr-checks.yml caps the PR title at 80; CONTRIBUTING points at the usual
# git convention for subjects. 72 keeps `git log --oneline` readable and clears both.
MAX_SUBJECT_LENGTH = 72


@dataclass(frozen=True)
class PRSpec:
    """One upstream PR branch's derivation recipe."""

    branch: str
    source_ref: str
    """Ref the PR branch is cut from (e.g. `upstream/master`, or another PR branch for stacking)."""
    mainline_ref: str
    """Ref content is pulled from (always the fork mainline)."""
    include_paths: tuple[str, ...]
    """Paths taken wholesale from `mainline_ref` via `git checkout -- <path>`."""
    upstream_ref: str = "upstream/master"
    """The true upstream base this PR ultimately targets, and the only sound ref to measure
    staleness against. When `source_ref` is another *derived* branch (stacking), that branch's
    content has already been collapsed to mainline's by its own derivation — so comparing
    against it hides every revert the stack inherits, and reports the lower branch's own
    derived commits as though they were work being dropped. Staleness is measured here."""
    patch_paths: tuple[str, ...] = ()
    """Paths where only the mainline-vs-`source_ref` diff is applied (shared files with
    content from multiple PRs interleaved; a wholesale take would pull in the other PR's
    content too)."""
    delete_paths: tuple[str, ...] = ()
    """Paths removed after the includes land (e.g. a submodule excluded from this PR)."""
    doc_rewrites: tuple[tuple[str, tuple[tuple[str, str], ...]], ...] = ()
    """(path, (old_text, new_text)...) — content rewrites applied after includes/patches
    land, for mentions of an excluded plugin that live in an otherwise-generic shared
    file, and for a sibling spec's lines in a file both specs take whole. Every path here must also be in include_paths (asserted in __post_init__) — a
    rewrite path missing from include_paths would be silently skipped by derive() and
    never scanned by verify()'s forbidden-terms grep, since that's scoped to include_paths
    too."""
    forbidden_terms: tuple[str, ...] = field(default_factory=lambda: ("qdrive", "claude"))
    """Case-insensitive terms that must not appear in any tracked file on the derived branch."""
    seam_tokens: tuple[str, ...] = ()
    """Symbols whose every base-app consumer must ship in this PR. A contribution seam is
    inert without the code that reads it — carrying all of `src/PluginSystem` while the QML
    that binds to `QGroundControl.pluginManager` stays behind yields a branch that compiles,
    passes its tests, and does nothing. `check_seam_consumers` is what makes that loud."""
    seam_exempt: tuple[str, ...] = ()
    """Paths allowed to mention a seam token without being included — prose that merely
    names the symbol, or this script itself."""

    commit_subject: str = ""
    """Conventional Commits subject for a spec that derives as one commit.

    Required unless `commit_groups` is set. There is no generic fallback on purpose: the
    old `Derive <branch> from <ref>` subject is not Conventional Commits, so every branch
    this harness produced would have failed .github/CONTRIBUTING.md's PR requirements the
    moment it was opened — invisible locally, because nothing on the fork checks it."""

    commit_body: tuple[str, ...] = ()
    """Paragraphs of the body under `commit_subject`, wrapped at 72 columns by `commit_message()`.

    Required with `commit_subject`, because the commit enters upstream history as it is. Say
    what the change does and why, in terms of the derived branch alone: the fork, this script
    and fork-internal plans do not exist there. A paragraph that starts with "- " wraps as a
    bullet."""

    commit_groups: tuple[tuple[str, tuple[str, ...]], ...] = ()
    """Ordered (subject, paths) groups, each committed separately.

    Empty means one synthetic commit for the whole branch, which is right for a spec of a
    few files. For a large spec it is not: a reviewer gets one commit of hundreds of files
    whose message says only that a script generated it, with no bisect granularity and none
    of the rationale that accumulated on mainline.

    Determinism is unaffected — the groups are declared here, so the same inputs still
    produce the same tree *and* now the same history on every re-derivation. Grouping is
    path-level like everything else: a group lists paths, never hunks.

    Every include/patch path must appear in exactly one group (asserted below). That is
    deliberate friction — adding a path to include_paths without saying which commit tells
    its story is the same unrecorded decision as adding it without a spec at all."""

    def __post_init__(self) -> None:
        assert self.branch != self.mainline_ref, (
            f"PRSpec.branch must not equal mainline_ref — 'branch -f' would reset the "
            f"fork mainline itself ({self.mainline_ref!r})"
        )
        for rewrite_path, _ in self.doc_rewrites:
            included = any(
                rewrite_path == inc or rewrite_path.startswith(f"{inc}/")
                for inc in self.include_paths
            )
            assert included, (
                f"doc_rewrites path {rewrite_path!r} on {self.branch!r} is not covered by "
                f"include_paths — it would be silently skipped by derive() and never "
                f"scanned by verify()'s forbidden-terms grep"
            )
        assert bool(self.commit_subject) != bool(self.commit_groups), (
            f"{self.branch!r} must set exactly one of commit_subject (one commit) or "
            f"commit_groups (a series) — neither leaves the branch with no message, both "
            f"leaves it ambiguous which one derive() should use"
        )
        for subject in [self.commit_subject, *(s for s, _ in self.commit_groups)]:
            if not subject:
                continue
            assert CONVENTIONAL_SUBJECT.match(subject), (
                f"{self.branch!r} subject is not Conventional Commits, which "
                f".github/CONTRIBUTING.md requires of every commit in a PR: {subject!r}"
            )
            assert len(subject) <= MAX_SUBJECT_LENGTH, (
                f"{self.branch!r} subject is {len(subject)} chars, over the "
                f"{MAX_SUBJECT_LENGTH} cap: {subject!r}"
            )
        assert bool(self.commit_subject) == bool(self.commit_body), (
            f"{self.branch!r} must set commit_body with commit_subject and only then — a "
            f"single commit needs a body that explains it, and commit_groups commit subjects only"
        )
        assert all(paragraph.strip() for paragraph in self.commit_body), (
            f"{self.branch!r} commit_body has an empty paragraph"
        )
        body_terms = [
            term
            for term in self.forbidden_terms
            if any(term.lower() in paragraph.lower() for paragraph in self.commit_body)
        ]
        assert not body_terms, (
            f"{self.branch!r} commit_body names {body_terms}, which must not reach upstream"
        )
        if self.commit_groups:
            grouped: list[str] = []
            for _subject, paths in self.commit_groups:
                grouped.extend(paths)
            duplicated = sorted({p for p in grouped if grouped.count(p) > 1})
            assert not duplicated, (
                f"commit_groups on {self.branch!r} list these paths more than once, so the "
                f"later group would commit nothing: {duplicated}"
            )
            declared = set(self.include_paths) | set(self.patch_paths)
            missing = sorted(declared - set(grouped))
            assert not missing, (
                f"commit_groups on {self.branch!r} omit {len(missing)} declared path(s) — "
                f"they would land in no commit at all: {missing}"
            )
            unknown = sorted(set(grouped) - declared)
            assert not unknown, (
                f"commit_groups on {self.branch!r} name paths absent from include_paths/"
                f"patch_paths, so nothing would be staged for them: {unknown}"
            )


# The Plugins page's sidebar sections in SettingsPages.json, from its icon line to the end of
# the entry. PLUGIN_CATALOG owns them; PLUGIN_SDK and VEHICLE_PROFILES strip them.
_PLUGINS_PAGE_SECTIONS = (
    '            "icon": "qrc:/InstrumentValueIcons/plugins.svg",\n'
    '            "sections": [\n'
    '                { "name": "Installed", "keywords": ["enable", "disable", "remove", "install"] },\n'
    '                { "name": "Browse", "keywords": ["catalog", "install", "update", "download"] }\n'
    "            ]\n"
)


# Fork-only lines in the two plugin READMEs, rewritten for upstream. PLUGIN_SDK takes both files
# whole, and so does PLUGIN_CATALOG, which is stacked on it, so both specs apply these.
_PLUGINS_README_REWRITES = (
    (
        "normal CMake commands after the call — see\n"
        "[`plugins/qdrive/CMakeLists.txt`](qdrive/CMakeLists.txt) for an example with extra Qt modules.",
        "normal CMake commands after the call — see `plugins/example/CMakeLists.txt`.",
    ),
    (
        "`plugins/example/CMakeLists.txt` and `plugins/qdrive/CMakeLists.txt`.",
        "`plugins/example/CMakeLists.txt`.",
    ),
    (
        "the tier every plugin in this tree uses (`example`, `qdrive`, and the test\n  fixture).",
        "the tier every plugin in this tree uses (`example` and the test\n  fixture).",
    ),
    (
        "plugin (out-of-tree QDrive included) can adopt it by adding its own manifest.",
        "plugin, including one built entirely out-of-tree, can adopt it by adding its "
        "own manifest.",
    ),
)
_PLUGIN_SYSTEM_README_REWRITES = (
    (
        "- `example/` — minimal plugin with a tool menu item\n- `qdrive/` — full-featured plugin with AWS integration\n",
        "- `example/` — minimal plugin with a tool menu item\n",
    ),
)

# The catalog's text in docs and a header that PLUGIN_SDK takes whole. PLUGIN_SDK strips it;
# PLUGIN_CATALOG takes the files back whole.
_CATALOG_PLUGINS_README = (
    "The Browse section of the same page installs packages from a plugin catalog: an `index.json`\n"
    "file, read from the address in the Catalog URL setting, that lists each plugin's versions and a\n"
    "package URL and SHA-256 for each platform. The index format and how to publish a plugin are in\n"
    "the [qgc-plugin-catalog README](https://github.com/jackhurley303/qgc-plugin-catalog#publish-a-plugin).\n"
    "\n"
)
_CATALOG_PLUGIN_SYSTEM_README = (
    "#### `PluginCatalog` and `PluginCatalogManager` — Plugin Catalog ([PluginCatalogManager.h](PluginCatalogManager.h))\n"
    "\n"
    "The Browse section of the Plugins settings page installs and updates plugins from a catalog: an\n"
    "`index.json` file at the address in the `catalogUrl` setting. An empty address turns the catalog\n"
    "off. The index format is in the\n"
    "[qgc-plugin-catalog README](https://github.com/jackhurley303/qgc-plugin-catalog#entry-format-schema-v1).\n"
    "\n"
    "- `PluginCatalog` parses the index (schema version 1). It ignores fields it does not know, and\n"
    "  drops packages for platform keys this build does not know.\n"
    "- `PluginCatalogManager` reads the index and offers, for each plugin, the newest version that runs\n"
    "  on this host. It downloads a package to a temporary folder and checks its SHA-256 and size\n"
    "  against the index. The package's `qgcplugin.json` must declare the entry's id, version and\n"
    "  tier. Then `QGCPluginManager::installPlugin()` installs it, or `stagePluginUpdate()` stages it\n"
    "  for the next start. Only a plugin installed from a package can be updated this way. An update\n"
    "  of a package in a folder not named after its id is installed at once, not staged.\n"
    "- An index or package URL must use `https`, or be local. A remote index cannot name a local\n"
    "  package or image. The index is not trusted, so its one-line text fields lose their line breaks,\n"
    "  and the QML shows its text as plain text.\n"
    "- iOS loads no plugin, so there the catalog can be browsed but installs nothing.\n"
    "\n"
)
_CATALOG_GUIDE_LINK = (
    "\nTo install plugins from a plugin catalog, see [Plugin Catalog](plugin_catalog.md).\n"
)
_CATALOG_SUMMARY_LINE = "    - [Plugin Catalog](qgc-user-guide/settings_view/plugin_catalog.md)\n"
# The Plugins and Vehicles user guide entries. PLUGIN_SDK and VEHICLE_PROFILES are siblings that
# both take these two index files whole, so each strips the other's entries.
_PLUGINS_SUMMARY_LINE = "  - [Plugins](qgc-user-guide/settings_view/plugins.md)\n"
_PLUGINS_SETTINGS_VIEW_ENTRY = (
    "**[Plugins](plugins.md)**\n<br>Install, approve, enable, disable and remove plugins.\n\n"
)
_VEHICLES_SUMMARY_LINE = "  - [Vehicles](qgc-user-guide/settings_view/vehicles.md)\n"
_VEHICLES_SETTINGS_VIEW_ENTRY = (
    "**[Vehicles](vehicles.md)**\n"
    "<br>Keep a library of your vehicles: frame, batteries, flight controller, sensors, registration "
    "and an image.\n\n"
)
_CATALOG_TEST_FRIEND = "    friend class PluginCatalogManagerTest;\n"


PLUGIN_SDK = PRSpec(
    branch="upstream-pr-plugin-sdk",
    # Stacked on GEOTAG_TLOG, which is stacked on REPLAY_FIDELITY. QGCGeoTagServiceImpl needs TLogParser
    # and GeoTagData's capture fields, and this spec shares files with REPLAY_FIDELITY.
    source_ref="upstream-pr-geotag-tlog",
    mainline_ref="plugin-infrastructure-with-qdrive",
    include_paths=(
        "src/PluginAPI",
        "src/PluginSystem",
        "test/PluginSystem",
        # The ABI watchdog's portable test; the patched-in macos.yml step runs it.
        "test/Portable/CMakeLists.txt",
        "test/Portable/PluginAbiTest.h",
        "test/Portable/PluginAbiTest.cc",
        "test/UnitTestFramework/BaseClasses/TempDirectoryTest.h",
        "test/UnitTestFramework/BaseClasses/CMakeLists.txt",
        "plugins/example",
        "plugins/README.md",
        "plugins/CMakeLists.txt",
        "cmake/modules/PluginHelpers.cmake",
        "cmake/install/InstallPluginSDK.cmake",
        "cmake/install/InstallPluginUIScripts.cmake",
        "cmake/install/QGCPluginAPIConfig.cmake.in",
        # The build-marker generator: included by PluginHelpers.cmake in-tree and
        # installed beside the config file above, so a standalone plugin calls the
        # same function rather than reimplementing it.
        "cmake/install/QGCPluginBuildMarker.cmake",
        # Derives the packaged form of the QGroundControl.PluginUI module from
        # src/PluginSystem/PluginUI/qmldir; InstallPluginSDK.cmake invokes it.
        "tools/derive_plugin_ui_sdk.py",
        "tools/tests/test_derive_plugin_ui_sdk.py",
        # The out-of-tree gate. Ships inside the SDK package (InstallPluginSDK.cmake), so a
        # third-party author runs the same tool CI does; the schema is its manifest contract.
        "tools/verify_plugin_out_of_tree.py",
        "tools/plugin-verify.schema.json",
        "tools/tests/test_verify_plugin_out_of_tree.py",
        # Captured `dumpbin /exports` output the gate's Windows parser is tested against.
        "tools/tests/fixtures/dumpbin",
        # The QML contract watchdog (out-of-tree-plugins.md U5), invoked by the patched-in
        # macos.yml step "Check QML contract (frozen-tier watchdog)". Without this the derived
        # branch's CI would call a script that doesn't exist on it.
        "tools/check_plugin_ui_contract.py",
        "tools/tests/test_check_plugin_ui_contract.py",
        # The .qgcplugin packer. Ships inside the SDK package alongside the gate above, so
        # an author produces packages against the same rules PluginInstaller enforces.
        "tools/pack_plugin.py",
        "tools/tests/test_pack_plugin.py",
        # Its script tree must list every top-level tools/ script (test_common_docs). The
        # harness scripts are not on this branch, so doc_rewrites strip their two lines.
        "tools/README.md",
        "src/QGCApplication.h",
        "src/QGCApplication.cc",
        "src/Comms/MAVLinkProtocol.h",
        "src/Comms/MAVLinkProtocol.cc",
        "test/AnalyzeView/MavlinkLogTest.h",
        "test/AnalyzeView/MavlinkLogTest.cc",
        "src/Comms/LogReplayLink.h",
        "src/Comms/LogReplayLink.cc",
        "src/Comms/LinkManager.h",
        "src/Comms/LinkManager.cc",
        "src/Comms/ReplaySeekApplier.h",
        "src/Comms/ReplaySeekApplier.cc",
        "src/Settings/SettingsManager.h",
        "src/Settings/SettingsManager.cc",
        "src/FactSystem/ParameterManager.h",
        "src/FactSystem/ParameterManager.cc",
        "src/MissionManager/PlanManager.h",
        "src/MissionManager/PlanManager.cc",
        "src/MissionManager/MissionManager.h",
        "src/Vehicle/TrajectoryPoints.h",
        "src/Vehicle/TrajectoryPoints.cc",
        "src/Vehicle/Vehicle.h",
        "src/Vehicle/Vehicle.cc",
        # The tool-drawer exit-path fix (360b27945): plugin-agnostic — any custom
        # toolbarSource that fails to load could strand the user with no exit. Folded into
        # this spec rather than a sibling (Open questions, decided): the trap only bites
        # plugin toolbars even though the file is core UI.
        "src/MainWindow/MainWindow.qml",
        # QGCGeoTagService reads positions from photos through ExifParser::readCoordinate. No other caller
        # needs it, so it is not in GEOTAG_TLOG.
        "src/AnalyzeView/GeoTag/ExifParser.h",
        "src/AnalyzeView/GeoTag/ExifParser.cc",
        "test/AnalyzeView/GeoTag/ExifParserTest.h",
        "test/AnalyzeView/GeoTag/ExifParserTest.cc",
        # The window of QGCLogViewerService shows this page
        "src/AnalyzeView/LogViewer/LogViewerPage.qml",
        "src/AnalyzeView/LogViewer/LogViewerAltChart.qml",
        "test/QmlUITests/CMakeLists.txt",
        "test/QmlUITests/ToolDrawerEscapeUITest.cc",
        "test/QmlUITests/ToolDrawerEscapeUITest.h",
        "src/FlyView/FlyViewGeoMap.qml",
        "src/FlyView/FlyViewPluginMapItems.qml",
        "src/FlyView/FlyViewPluginPanel.qml",
        "src/FlyView/FlyViewPluginButtonStrip.qml",
        "src/FlyView/FlightDisplayViewReplayVideo.qml",
        "src/FlyView/CMakeLists.txt",
        "src/PlanView/PlanViewPluginPanel.qml",
        "src/PlanView/PlanViewPluginButtonStrip.qml",
        "src/PlanView/PlanViewActionContext.h",
        "src/PlanView/PlanViewActionContext.cc",
        "src/PlanView/CMakeLists.txt",
        # The consumption side of the contribution seams. QGCPluginManager's five
        # Q_PROPERTYs (toolMenuItems, replayExtension, flyViewPanelItems,
        # flyViewMapItems, planViewPanelItems) are inert without these: QGroundControlQmlGlobal is what
        # puts `pluginManager` on the QML global in the first place, and the rest are the
        # only things that bind to it. Their CMake registration lives in
        # src/QmlControls/ and src/Toolbar/CMakeLists.txt, both unmodified upstream.
        "src/QmlControls/QGroundControlQmlGlobal.h",
        "src/QmlControls/QGroundControlQmlGlobal.cc",
        "src/FlyView/FlyView.qml",
        "src/FlyView/FlyViewVideo.qml",
        "src/VideoManager/VideoManager.cc",
        "src/FlyView/FlyViewWidgetLayer.qml",
        "src/PlanView/PlanView.qml",
        "src/Toolbar/SelectViewDropdown.qml",
        "src/AppSettings/PluginSettings.qml",
        "src/AppSettings/CMakeLists.txt",
        # "Install plugin…" on Android: the native picker's copy accepts a caller-named file
        # extension, so PluginPackagePicker can stage a .qgcplugin through it.
        "android/src/org/mavlink/qgroundcontrol/QGCActivity.java",
        "android/src/test/java/org/mavlink/qgroundcontrol/QGCActivityTest.java",
        "src/Android/AndroidInterface.h",
        "src/Android/AndroidInterface.cc",
        "src/Settings/PluginSettings.h",
        "src/Settings/PluginSettings.cc",
        "src/Settings/CMakeLists.txt",
        # Registration-by-data for the settings page above. PluginSettings.qml is inert
        # without the SettingsPages.json entry that lists it and the icon that entry names:
        # the page ships, nothing links to it, and `qrc:/InstrumentValueIcons/plugins.svg`
        # dangles. seam_tokens cannot catch this — the reference is a JSON string, not a
        # symbol any grep for QGCPluginManager would see.
        "src/AppSettings/pages/SettingsPages.json",
        "resources/InstrumentValueIcons/plugins.svg",
        # FactMetaData backing PluginSettings.cc's settings group. An empty facts list is
        # still load-bearing: SettingsManager resolves the group by file at startup.
        "src/Settings/Plugin.SettingsGroup.json",
        # The core-plugin side of the split between the compiled-in core plugin and runtime
        # plugins (3aa59f821). QGCCorePlugin is what hands the runtime plugin system its
        # entry point, so PR 1 does not build without this delta.
        "src/API/QGCCorePlugin.h",
        "src/API/QGCCorePlugin.cc",
        "src/API/README.md",
        # The plan-view toolbar's plugin indicator strip (22b5e1cb2) — the PlanView half of
        # the same contribution seam FlyView's panels use.
        "src/PlanView/PlanToolBarIndicators.qml",
        # macOS release signing. Under the hardened runtime dyld refuses to load any library
        # not signed by the app's own Team ID, so without this entitlement a correctly-signed
        # third-party plugin cannot load in a release build at all — the SDK ships and does
        # nothing on the one configuration users actually install.
        "cmake/install/SignMacBundle.cmake",
        "deploy/macos/qgroundcontrol-release.entitlements",
        # Covers LogReplayConfiguration::deferStreamStart, which is this PR's addition to
        # LogReplayLink (not replay-fidelity's). The file exists and is registered upstream,
        # so a wholesale take needs no CMake change.
        "test/Comms/LinkConfigurationTest.h",
        "test/Comms/LinkConfigurationTest.cc",
        "src/Comms/CMakeLists.txt",
        "src/MAVLink/CMakeLists.txt",
        "CMakeLists.txt",
        "src/CMakeLists.txt",
        "src/qgc_version.h.in",
        "test/CMakeLists.txt",
        # User and developer docs for the Plugins settings page and the replay player.
        "docs/en/qgc-user-guide/settings_view/plugins.md",
        "docs/en/qgc-user-guide/settings_view/settings_view.md",
        "docs/en/SUMMARY.md",
        "docs/en/qgc-dev-guide/views/fly.md",
        # Both state the count of portable tests, which PluginAbiTest raises to eleven.
        "test/README.md",
        ".github/ci-notes/platforms.md",
    ),
    patch_paths=(
        ".github/workflows/macos.yml",
        ".github/workflows/linux.yml",
        # Asserts linux.yml's Configure extra-args, which carry a second flag on this branch.
        "tools/tests/ci/contracts/test_appimage_packaging_contract.py",
        ".github/workflows/windows.yml",
        ".github/workflows/android.yml",
        # Installs QGCPluginAPI.dll in the Runtime component on Windows, so the installed app
        # starts. A patch, because the file carries the rest of the fork's install rules. NB the
        # patch is the whole source_ref→mainline delta on this path, so a second fork-only edit
        # landing here would ride along and need splitting out.
        "cmake/install/Install.cmake",
        # Shared with every other hook in the file, so it is patched rather than taken
        # wholesale. The delta this PR needs is the schema hook for plugin-verify.json —
        # without it the branch would carry the schema and the manifests with nothing
        # enforcing them. NB the patch is the whole source_ref→mainline delta on this path,
        # so a second fork-only hook landing here would ride along and need splitting out.
        ".pre-commit-config.yaml",
    ),
    # PLUGIN_CATALOG is stacked on this spec and owns these files. This spec takes
    # src/PluginSystem and test/PluginSystem whole, so it drops them again, and strips
    # their CMake lines in the doc_rewrites below.
    delete_paths=(
        "plugins/qdrive",
        ".gitmodules",
        "src/PluginSystem/PluginCatalog.h",
        "src/PluginSystem/PluginCatalog.cc",
        "test/PluginSystem/PluginCatalogTest.h",
        "test/PluginSystem/PluginCatalogTest.cc",
        "src/PluginSystem/PluginCatalogManager.h",
        "src/PluginSystem/PluginCatalogManager.cc",
        "test/PluginSystem/PluginCatalogManagerTest.h",
        "test/PluginSystem/PluginCatalogManagerTest.cc",
    ),
    seam_tokens=("QGCPluginManager", "QGroundControl.pluginManager"),
    seam_exempt=(
        # src/API/README.md was exempt here while it stayed behind on mainline; it now
        # ships in include_paths, which already suppresses the seam check.
        "tools/derive_pr_branch.py",  # this file names the tokens it checks for
        # Uses a real base-app path as fixture data, so it mentions the token without
        # consuming the seam. Test data that mirrors a production symbol trips greps
        # written against production.
        "tools/tests/test_check_pr_routing.py",
        # Catalog QML owned by the stacked PLUGIN_CATALOG spec. Their doc comments name
        # QGCPluginManager.knownPlugins; neither file is on this branch, and neither reads the
        # seam in code.
        "src/AppSettings/PluginCatalogInstalledExtras.qml",
        "src/AppSettings/PluginCatalogUpdateButton.qml",
    ),
    # Six commits instead of one 165-file blob. The order is a reading order for a reviewer
    # who has never seen this work: the ABI boundary first, then the system behind it, then
    # what it lets a plugin reach, then where a plugin shows up, then a worked example, then
    # the gates that keep it honest. Each builds on the last; none is independently mergeable
    # (that is what the PR is for), which is why these are commits and not further stacking.
    commit_groups=(
        (
            "feat(PluginAPI): add the plugin SDK boundary library",
            (
                "src/PluginAPI",
                "cmake/install/QGCPluginAPIConfig.cmake.in",
            ),
        ),
        (
            "feat(PluginSystem): add the runtime plugin system",
            (
                "src/PluginSystem",
                # PluginPackagePicker calls the picker's extension-taking form
                "android/src/org/mavlink/qgroundcontrol/QGCActivity.java",
                "src/Android/AndroidInterface.h",
                "src/Android/AndroidInterface.cc",
                "src/API/QGCCorePlugin.h",
                "src/API/QGCCorePlugin.cc",
                "src/API/README.md",
                "src/Settings/PluginSettings.h",
                "src/Settings/PluginSettings.cc",
                "src/Settings/Plugin.SettingsGroup.json",
                "src/Settings/SettingsManager.h",
                "src/Settings/SettingsManager.cc",
                "src/Settings/CMakeLists.txt",
                "src/QGCApplication.h",
                "src/QGCApplication.cc",
                "src/qgc_version.h.in",
                "CMakeLists.txt",
                "src/CMakeLists.txt",
            ),
        ),
        (
            "feat(PluginSystem): expose host services to plugins",
            (
                "src/Comms/MAVLinkProtocol.h",
                "src/Comms/MAVLinkProtocol.cc",
                "src/AnalyzeView/GeoTag/ExifParser.h",
                "src/AnalyzeView/GeoTag/ExifParser.cc",
                "test/AnalyzeView/MavlinkLogTest.h",
                "test/AnalyzeView/MavlinkLogTest.cc",
                "src/Comms/LogReplayLink.h",
                "src/Comms/LogReplayLink.cc",
                "src/Comms/LinkManager.h",
                "src/Comms/LinkManager.cc",
                "src/Comms/ReplaySeekApplier.h",
                "src/Comms/ReplaySeekApplier.cc",
                "src/Comms/CMakeLists.txt",
                "src/FactSystem/ParameterManager.h",
                "src/FactSystem/ParameterManager.cc",
                "src/MissionManager/PlanManager.h",
                "src/MissionManager/PlanManager.cc",
                "src/MissionManager/MissionManager.h",
                "src/Vehicle/TrajectoryPoints.h",
                "src/Vehicle/TrajectoryPoints.cc",
                "src/Vehicle/Vehicle.h",
                "src/Vehicle/Vehicle.cc",
                "src/MAVLink/CMakeLists.txt",
            ),
        ),
        (
            "feat(PluginSystem): add plugin contribution points to the UI",
            (
                "src/QmlControls/QGroundControlQmlGlobal.h",
                "src/QmlControls/QGroundControlQmlGlobal.cc",
                "src/FlyView/FlyViewGeoMap.qml",
                "src/FlyView/FlyViewPluginMapItems.qml",
                "src/FlyView/FlyViewPluginPanel.qml",
                "src/FlyView/FlyViewPluginButtonStrip.qml",
                "src/FlyView/FlightDisplayViewReplayVideo.qml",
                "src/FlyView/FlyView.qml",
                "src/FlyView/FlyViewVideo.qml",
                "src/VideoManager/VideoManager.cc",
                "src/FlyView/FlyViewWidgetLayer.qml",
                "src/FlyView/CMakeLists.txt",
                "src/PlanView/PlanViewPluginPanel.qml",
                "src/PlanView/PlanViewPluginButtonStrip.qml",
                "src/PlanView/PlanViewActionContext.h",
                "src/PlanView/PlanViewActionContext.cc",
                "src/PlanView/PlanView.qml",
                "src/PlanView/PlanToolBarIndicators.qml",
                "src/PlanView/CMakeLists.txt",
                "src/Toolbar/SelectViewDropdown.qml",
                "src/AppSettings/PluginSettings.qml",
                "src/AppSettings/pages/SettingsPages.json",
                "src/AppSettings/CMakeLists.txt",
                "resources/InstrumentValueIcons/plugins.svg",
                "src/MainWindow/MainWindow.qml",
                "src/AnalyzeView/LogViewer/LogViewerPage.qml",
                "src/AnalyzeView/LogViewer/LogViewerAltChart.qml",
                "docs/en/qgc-user-guide/settings_view/plugins.md",
                "docs/en/qgc-user-guide/settings_view/settings_view.md",
                "docs/en/SUMMARY.md",
                "docs/en/qgc-dev-guide/views/fly.md",
            ),
        ),
        (
            "feat(PluginSystem): add the example plugin and SDK packaging",
            (
                "plugins/example",
                "plugins/README.md",
                "plugins/CMakeLists.txt",
                "cmake/modules/PluginHelpers.cmake",
                "cmake/install/InstallPluginSDK.cmake",
                "cmake/install/Install.cmake",
                "cmake/install/InstallPluginUIScripts.cmake",
                "cmake/install/QGCPluginBuildMarker.cmake",
                "tools/derive_plugin_ui_sdk.py",
                "tools/pack_plugin.py",
                "cmake/install/SignMacBundle.cmake",
                "deploy/macos/qgroundcontrol-release.entitlements",
            ),
        ),
        (
            "test(PluginSystem): add plugin system tests and CI gates",
            (
                "test/PluginSystem",
                "test/AnalyzeView/GeoTag/ExifParserTest.h",
                "test/AnalyzeView/GeoTag/ExifParserTest.cc",
                "test/Portable/CMakeLists.txt",
                "test/Portable/PluginAbiTest.h",
                "test/Portable/PluginAbiTest.cc",
                "test/UnitTestFramework/BaseClasses/TempDirectoryTest.h",
                "test/UnitTestFramework/BaseClasses/CMakeLists.txt",
                "test/QmlUITests/ToolDrawerEscapeUITest.h",
                "test/QmlUITests/ToolDrawerEscapeUITest.cc",
                "test/QmlUITests/CMakeLists.txt",
                "test/Comms/LinkConfigurationTest.h",
                "test/Comms/LinkConfigurationTest.cc",
                "android/src/test/java/org/mavlink/qgroundcontrol/QGCActivityTest.java",
                "test/CMakeLists.txt",
                "tools/verify_plugin_out_of_tree.py",
                "tools/plugin-verify.schema.json",
                "tools/check_plugin_ui_contract.py",
                "tools/tests/test_derive_plugin_ui_sdk.py",
                "tools/tests/test_verify_plugin_out_of_tree.py",
                "tools/tests/fixtures/dumpbin",
                "tools/tests/test_check_plugin_ui_contract.py",
                "tools/tests/test_pack_plugin.py",
                "tools/README.md",
                "test/README.md",
                ".github/ci-notes/platforms.md",
                ".github/workflows/macos.yml",
                ".github/workflows/linux.yml",
                "tools/tests/ci/contracts/test_appimage_packaging_contract.py",
                ".github/workflows/windows.yml",
                ".github/workflows/android.yml",
                ".pre-commit-config.yaml",
            ),
        ),
    ),
    doc_rewrites=(
        (
            "tools/README.md",
            (
                (
                    "├── check_pr_routing.py      # Audit upstream PR routing coverage, read-only\n",
                    "",
                ),
                (
                    "├── derive_pr_branch.py      # Derive upstream PR branches from mainline\n",
                    "",
                ),
                # tools/beta/ is the fork's beta release tooling and is not on this branch
                (
                    "├── beta/                    # Beta branch generator and release collector (BetaSpec, "
                    "make_beta_branch.py, collect_release.py)\n",
                    "",
                ),
            ),
        ),
        ("plugins/README.md", (*_PLUGINS_README_REWRITES, (_CATALOG_PLUGINS_README, ""))),
        (
            "src/PluginSystem/README.md",
            (*_PLUGIN_SYSTEM_README_REWRITES, (_CATALOG_PLUGIN_SYSTEM_README, "")),
        ),
        (
            "src/MAVLink/CMakeLists.txt",
            (
                (
                    "# Export as CACHE INTERNAL so SDK-tier plugins (e.g. plugins/qdrive/CMakeLists.txt)\n"
                    "# can consume these paths directly.",
                    "# Export as CACHE INTERNAL so SDK-tier plugins can consume these paths directly.",
                ),
            ),
        ),
        (
            "src/PluginSystem/CMakeLists.txt",
            (
                ("        PluginCatalog.cc\n        PluginCatalog.h\n", ""),
                ("        PluginCatalogManager.cc\n        PluginCatalogManager.h\n", ""),
            ),
        ),
        (
            "test/PluginSystem/CMakeLists.txt",
            (
                ("        PluginCatalogTest.cc\n        PluginCatalogTest.h\n", ""),
                ("add_qgc_test(PluginCatalogTest LABELS Unit)\n", ""),
                ("        PluginCatalogManagerTest.cc\n        PluginCatalogManagerTest.h\n", ""),
                ("add_qgc_test(PluginCatalogManagerTest LABELS Unit)\n", ""),
            ),
        ),
        # Catalog-only lines in files this spec owns. PLUGIN_CATALOG takes the files back
        # whole, so on that branch they return. QGCPluginLoader::platformKey() stays: this
        # spec's PluginLoaderGateTest calls it.
        ("src/Settings/PluginSettings.h", (("    DEFINE_SETTINGFACT(catalogUrl)\n\n", ""),)),
        ("src/PluginSystem/QGCPluginManager.h", ((_CATALOG_TEST_FRIEND, ""),)),
        ("docs/en/qgc-user-guide/settings_view/plugins.md", ((_CATALOG_GUIDE_LINK, ""),)),
        ("docs/en/SUMMARY.md", ((_CATALOG_SUMMARY_LINE, ""), (_VEHICLES_SUMMARY_LINE, ""))),
        (
            "docs/en/qgc-user-guide/settings_view/settings_view.md",
            ((_VEHICLES_SETTINGS_VIEW_ENTRY, ""),),
        ),
        (
            "src/Settings/PluginSettings.cc",
            (("DECLARE_SETTINGSFACT(PluginSettings, catalogUrl)\n\n", ""),),
        ),
        (
            "src/Settings/Plugin.SettingsGroup.json",
            (
                (
                    '    "QGC.MetaData.Facts": [\n'
                    "        {\n"
                    '            "name": "catalogUrl",\n'
                    '            "shortDesc": "Address of the plugin catalog index. Leave empty to turn the catalog off.",\n'
                    '            "type": "string",\n'
                    '            "default": "https://jackhurley303.github.io/qgc-plugin-catalog/index.json",\n'
                    '            "label": "Catalog URL",\n'
                    '            "keywords": "plugin,catalog,url"\n'
                    "        }\n"
                    "    ]\n",
                    '    "QGC.MetaData.Facts": []\n',
                ),
            ),
        ),
        # UI_TEST_TIME_LIMITS is a sibling that takes this file whole too. Put upstream's limits back;
        # that spec strips this one's lines in turn.
        (
            "test/QmlUITests/CMakeLists.txt",
            (
                (
                    "add_qgc_test(TopLevelViewsTest LABELS Integration NoSanitizer TIMEOUT 120 SHARDS 2)",
                    "add_qgc_test(TopLevelViewsTest LABELS Integration NoSanitizer TIMEOUT 120)",
                ),
                (
                    "add_qgc_test(AppCloseWarningUITest LABELS Integration NoSanitizer TIMEOUT 240 SHARDS 5)",
                    "add_qgc_test(AppCloseWarningUITest LABELS Integration NoSanitizer TIMEOUT 120 SHARDS 5)",
                ),
                (
                    "add_qgc_test(FlyViewGeoUITest LABELS Integration NoSanitizer TIMEOUT 120 SHARDS 4 ",
                    "add_qgc_test(FlyViewGeoUITest LABELS Integration NoSanitizer TIMEOUT 120 ",
                ),
                (
                    "add_qgc_test(PlanPanelUITest LABELS Integration NoSanitizer StockUI TIMEOUT 180 SHARDS 15 ",
                    "add_qgc_test(PlanPanelUITest LABELS Integration NoSanitizer StockUI TIMEOUT 180 SHARDS 3 ",
                ),
            ),
        ),
        # VEHICLE_PROFILES is a sibling that takes these four files whole too. Strip its lines,
        # or this branch would add_subdirectory(VehicleProfile) without the folder. That spec
        # strips this one's lines in turn.
        ("src/CMakeLists.txt", (("add_subdirectory(VehicleProfile)\n", ""),)),
        ("test/CMakeLists.txt", (("add_subdirectory(VehicleProfile)\n", ""),)),
        (
            "src/AppSettings/CMakeLists.txt",
            (
                ("        VehicleProfileSettings.qml\n", ""),
                (
                    "        PluginCatalogBrowse.qml\n"
                    "        PluginCatalogInstalledExtras.qml\n"
                    "        PluginCatalogInstaller.qml\n"
                    "        PluginCatalogUpdateButton.qml\n",
                    "",
                ),
            ),
        ),
        # The catalog UI is new files this spec never takes (PLUGIN_CATALOG does), so the
        # places the page instantiates or binds them go too, or the page would name types the
        # branch does not have.
        (
            "src/AppSettings/PluginSettings.qml",
            (
                ("    PluginCatalogInstaller {\n        id: catalogInstaller\n    }\n\n", ""),
                ("        visible:            root.sectionFilter !== 1\n", ""),
                (
                    '            enabled:            PluginCatalogManager.installingId === "" && !packagePicker.picking\n',
                    "            enabled:            !packagePicker.picking\n",
                ),
                ('                    enabled:    PluginCatalogManager.installingId === ""\n', ""),
                (
                    "                PluginCatalogUpdateButton {\n"
                    "                    plugin:     modelData\n"
                    "                    installer:  catalogInstaller\n"
                    "                }\n\n",
                    "",
                ),
                (
                    "\n                    PluginCatalogInstalledExtras {\n"
                    "                        plugin:     modelData\n"
                    "                        installer:  catalogInstaller\n"
                    "                    }\n",
                    "",
                ),
                (
                    "\n    PluginCatalogBrowse {\n"
                    "        visible:    root.sectionFilter !== 0\n"
                    "        installer:  catalogInstaller\n"
                    "    }\n",
                    "",
                ),
            ),
        ),
        # The Installed / Browse sections exist for the catalog's Browse view, and this
        # branch's settings generator has no 'sections' key.
        (
            "src/AppSettings/pages/SettingsPages.json",
            (
                (
                    "        {\n"
                    '            "name": "Vehicles",\n'
                    '            "qml": "VehicleProfileSettings.qml",\n'
                    '            "icon": "qrc:/InstrumentValueIcons/drone.svg"\n'
                    "        },\n",
                    "",
                ),
                (
                    _PLUGINS_PAGE_SECTIONS,
                    '            "icon": "qrc:/InstrumentValueIcons/plugins.svg"\n',
                ),
            ),
        ),
    ),
)

# QGCLogViewerService drives the Log Viewer through this block. REPLAY_FIDELITY and PLUGIN_SDK both take
# the page whole, so REPLAY_FIDELITY strips the block and the dialog owner which the block defines.
_LOG_VIEWER_PAGE = "src/AnalyzeView/LogViewer/LogViewerPage.qml"
_LOG_VIEWER_HOST_CONTROL = """\
            // Host control: QGCLogViewerServiceImpl drives the page of its own window through this object.
            // Nothing calls it in a page that the user opened, so that page never moves.
            onPendingBinFileChanged: {
                if (pendingBinFile === "") {
                    // Later than the centerCursor call of the load
                    Qt.callLater(hostControl.reportLoad)
                } else {
                    hostControl.checkLog(pendingBinFile)
                }
            }

            QtObject {
                id: hostControl
                objectName: "logViewer_hostControl"

                property string _file: ""       // empty when the host has no log in this page
                property bool _loading: false
                property var _cursorTime: undefined

                signal opened()
                signal failed(string reason)
                signal released()

                function openLog(file) {
                    _file = ""
                    _cursorTime = undefined
                    clearLoadedLogState(true)
                    pendingBinFile = ""
                    // Closes the message about the previous log
                    loadMessageOwner.active = false
                    loadMessageOwner.active = true
                    _file = file
                    _loading = true
                    // The route of a file that the user picks
                    openDialog.acceptedForLoad(file)
                    if (pendingBinFile === "") {
                        Qt.callLater(reportLoad)
                    }
                }

                function reportLoad() {
                    if (!_loading || pendingBinFile !== "") {
                        return
                    }
                    _loading = false
                    if (logViewerController.currentLogPath === _file) {
                        showCursor()
                        opened()
                    } else {
                        failed(logParser.parseError !== "" ? logParser.parseError : qsTr("The log could not be opened."))
                    }
                }

                // The page belongs to the user from the moment it takes another log
                function checkLog(file) {
                    if (_file !== "" && (!_loading || file !== _file)) {
                        _file = ""
                        _loading = false
                        released()
                    }
                }

                function setCursorTime(secs) {
                    _cursorTime = secs
                    showCursor()
                }

                // showCursor reports its own time here too
                function releaseCursor(t) {
                    if (_file === "" || _loading || t === _cursorTime) {
                        return
                    }
                    _cursorTime = undefined
                    // The altitude chart centers all cursors when it is shown without one
                    _altChart.setSharedCursor(t)
                }

                function showCursor() {
                    if (_file === "" || _loading || _cursorTime === undefined || !logViewerController.hasLoadedLog || !isFirmwareLog) {
                        return
                    }
                    if (_cursorTime >= logParser.minTimestamp && _cursorTime <= logParser.maxTimestamp) {
                        logViewerChart.setSharedCursor(_cursorTime)
                        logViewerChart.cursorMoved(_cursorTime)
                    } else {
                        logViewerChart.clearMarker()
                        _altChart.clearCursor()
                        _mapTab._markerVisible = false
                        _mapTab._sharedCursorT = NaN
                    }
                }
            }

            // A dialog closes when its owner is destroyed
            Loader {
                id: loadMessageOwner
                visible: false
                sourceComponent: Item { }
            }

            Connections {
                target: logViewerController
                function onCurrentLogPathChanged() { hostControl.checkLog(logViewerController.currentLogPath) }
            }

            Connections {
                target: logViewerChart
                function onCursorMoved(t) { hostControl.releaseCursor(t) }
            }

            Connections {
                target: _altChart
                // The chart centers all cursors when it is first shown
                function onVisibleChanged() { Qt.callLater(hostControl.showCursor) }
                function onCursorMoved(t) { hostControl.releaseCursor(t) }
            }

"""

REPLAY_FIDELITY = PRSpec(
    branch="upstream-pr-replay-fidelity",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(Comms): rebuild replay state when seeking a log",
    commit_body=(
        "Seeking in a telemetry log replay moved only the read position. The vehicle kept the "
        "parameters, the mission, fence and rally items, the flight path, and the flight time "
        "and distance it had before the seek, so the screen showed a state the log never held "
        "at that point.",
        "LogReplayLink now builds a timeline of mission uploads and parameter changes from the "
        "messages that playback and seek already read, so the timeline costs no extra file "
        "reads. After a seek it reports the mission items of each mission type and the "
        "parameter values at the seek point, and it rebuilds the flight path, flight time and "
        "flight distance up to that point.",
        "ReplaySeekApplier, which LinkManager creates with each replay link, applies those "
        "results to the replayed vehicle. PlanManager loads the mission items without a MAVLink "
        "transfer, and ParameterManager sets the parameters without sending anything. A "
        "parameter whose first recorded change comes after the seek point goes back to the "
        "value it held first.",
        "A seek applies only to the vehicle on the replay link, never to a live vehicle. A "
        "caller can register a params file (ParameterManager::registerReplayParamFile) and a "
        "plan file (Vehicle::registerReplayPlanFile) that give the state before the first "
        "recorded change.",
        "For the whole replay session, paused included, live telemetry logging and new "
        "connections are held off. A log that holds only HIGH_LATENCY or HIGH_LATENCY2 "
        "messages also starts a replay. The replay slider seeks when the handle is released, "
        "not on every step of a drag, and playback does not move a held handle. LinkManager "
        "exposes the active replay link as activeLogReplayLink. A log that cannot be read, or a "
        "replay stopped before it connects, now releases its link. Play and seek do nothing while a "
        "caller holds the stream (deferStreamStart) and has not called beginStream().",
    ),
    include_paths=(
        "src/Comms/LogReplayLink.h",
        "src/Comms/LogReplayLink.cc",
        "src/Comms/LogReplayLinkController.cc",
        "src/Comms/ReplaySeekApplier.h",
        "src/Comms/ReplaySeekApplier.cc",
        "src/Comms/LinkManager.h",
        "src/Comms/LinkManager.cc",
        "src/Comms/CMakeLists.txt",
        "src/FactSystem/ParameterManager.h",
        "src/FactSystem/ParameterManager.cc",
        "src/MissionManager/PlanManager.h",
        "src/MissionManager/PlanManager.cc",
        "src/MissionManager/MissionManager.h",
        "src/MissionManager/PlanMasterController.cc",
        "src/Vehicle/TrajectoryPoints.h",
        "src/Vehicle/TrajectoryPoints.cc",
        "src/Vehicle/Vehicle.h",
        "src/Vehicle/Vehicle.cc",
        "src/GeoMap/GeoMapFlightPath.qml",
        "src/QmlControls/LogReplayStatusBar.qml",
        "src/AnalyzeView/LogViewer/LogViewerPage.qml",
        "test/Comms/LogReplayLinkTest.h",
        "test/Comms/LogReplayLinkTest.cc",
        "test/Comms/ReplaySeekApplierTest.h",
        "test/Comms/ReplaySeekApplierTest.cc",
        "test/Comms/SyntheticTlog.h",
        "test/Comms/SyntheticTlog.cc",
        "test/Comms/CMakeLists.txt",
        "test/FactSystem/ParameterManagerTest.h",
        "test/FactSystem/ParameterManagerTest.cc",
    ),
    doc_rewrites=(
        (
            "src/FactSystem/ParameterManager.h",
            (("    friend class QGCParameterDiffServiceImpl;\n", ""),),
        ),
        (
            _LOG_VIEWER_PAGE,
            (
                (_LOG_VIEWER_HOST_CONTROL, ""),
                (
                    'showMessageDialog(loadMessageOwner.item, qsTr("Log Viewer"), errorMessage)',
                    'showMessageDialog(logViewerPage, qsTr("Log Viewer"), errorMessage)',
                ),
                (
                    "                                loadMessageOwner.item,\n",
                    "                                logViewerPage,\n",
                ),
            ),
        ),
    ),
)

GSTREAMER_RPATH = PRSpec(
    branch="upstream-pr-gstreamer-rpath",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(GStreamer): stop shadowing Qt's FFmpeg libraries",
    commit_body=(
        "On macOS the GStreamer SDK ships its own FFmpeg libraries under the same install names "
        "that Qt's FFmpeg media plugin loads, such as @rpath/libavformat.NN.dylib. The "
        "QGroundControl executable listed the SDK's lib folder ahead of Qt's in its rpath, so "
        "the plugin resolved the SDK's copies. They lack symbols the plugin needs, for example "
        "av_buffer_create, so the plugin failed to load. Qt then fell back to the AVFoundation "
        "backend, which cannot demux Matroska.",
        "The SDK's gstreamer-1.0.pc adds an rpath to the SDK as a raw -Wl,-rpath, link flag, "
        "which the linker places ahead of every rpath that CMake writes. On macOS the GStreamer "
        "targets now drop that flag, and the build rpath names Qt's lib folder first, then the "
        "SDK's.",
    ),
    # Independent of the other two specs — a stock-QGC defect fix (routing rule 1), sharing no
    # file with them, so it is a sibling of replay-fidelity rather than stacked on it. Both
    # paths are unmodified-upstream on mainline apart from this fix, which is what makes a
    # wholesale take sound here.
    include_paths=(
        "cmake/GStreamer/Targets.cmake",
        "src/VideoManager/GStreamer/CMakeLists.txt",
    ),
)

# The three specs below replace hand-authored branches of the same name that predated this
# harness. Each is a routing-rule-1 fix — it improves stock QGC with no plugin loaded — and
# each shares no file with any other spec, so all three are independent siblings rather than
# part of the plugin-sdk stack. Deriving them force-updates the old hand-made branches, which
# is the point: a hand-maintained PR branch drifts silently (all three sat 103 commits behind
# upstream with no spec to measure them against).

# PlatformTest.cc holds lines of two sibling specs, MEDIA_BACKEND and TEST_WINDOWS_EXPECTATIONS. Each
# one strips the other's.
_PLATFORM_TEST = "test/Utilities/Platform/PlatformTest.cc"
_PLATFORM_TEST_DECODER_CASE = (
    "\n"
    "void PlatformTest::_testInitializeTurnsOffVideoToolboxDecoding()\n"
    "{\n"
    '    TestFixtures::EnvVarFixture restoreDecoders("QT_FFMPEG_DECODING_HW_DEVICE_TYPES");\n'
    '    TestFixtures::EnvVarFixture restoreConsole("QT_ASSUME_STDERR_HAS_CONSOLE");\n'
    '    TestFixtures::EnvVarFixture restoreLogging("QT_FORCE_STDERR_LOGGING");\n'
    '    TestFixtures::EnvVarFixture restoreQpa("QT_QPA_PLATFORM");\n'
    "\n"
    "    QGCCommandLineParser::CommandLineParseResult args;\n"
    "    args.runningUnitTests = true;\n"
    "    args.allowMultiple = true;\n"
    '    char appName[] = "qgc-unit-test";\n'
    "    char* argv[] = {appName};\n"
    "\n"
    '    (void) qunsetenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES");\n'
    "    QVERIFY(!Platform::initialize(1, argv, args).has_value());\n"
    "#if defined(Q_OS_MACOS) || defined(Q_OS_IOS)\n"
    '    QCOMPARE(qgetenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES"), QByteArray(","));\n'
    "#else\n"
    '    QVERIFY(!qEnvironmentVariableIsSet("QT_FFMPEG_DECODING_HW_DEVICE_TYPES"));\n'
    "#endif\n"
    "\n"
    "    // A value set before launch wins\n"
    '    (void) qputenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES", "videotoolbox");\n'
    "    QVERIFY(!Platform::initialize(1, argv, args).has_value());\n"
    '    QCOMPARE(qgetenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES"), QByteArray("videotoolbox"));\n'
    "}\n"
)
_PLATFORM_TEST_STDERR_CHECKS = (
    "#if defined(Q_OS_UNIX) && !defined(Q_OS_ANDROID)\n"
    "    // Platform::initialize sets both only on Unix other than Android.\n"
    '    QCOMPARE(qgetenv("QT_ASSUME_STDERR_HAS_CONSOLE"), QByteArray("1"));\n'
    '    QCOMPARE(qgetenv("QT_FORCE_STDERR_LOGGING"), QByteArray("1"));\n'
    "#else\n"
    '    QVERIFY(!qEnvironmentVariableIsSet("QT_ASSUME_STDERR_HAS_CONSOLE"));\n'
    '    QVERIFY(!qEnvironmentVariableIsSet("QT_FORCE_STDERR_LOGGING"));\n'
    "#endif\n"
)
_PLATFORM_TEST_STDERR_CHECKS_UPSTREAM = (
    '    QCOMPARE(qgetenv("QT_ASSUME_STDERR_HAS_CONSOLE"), QByteArray("1"));\n'
    '    QCOMPARE(qgetenv("QT_FORCE_STDERR_LOGGING"), QByteArray("1"));\n'
)

MEDIA_BACKEND = PRSpec(
    branch="upstream-pr-media-backend",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(Platform): decode Qt Multimedia video in software on Apple",
    commit_body=(
        "Qt Multimedia's FFmpeg backend turns frames that VideoToolbox decodes into Metal "
        "textures, which crashed with a use-after-free on Qt 6.10.3 and 6.11.1. A stress run on "
        "Qt 6.12.0 did not reproduce it. On macOS and iOS QGroundControl now sets "
        'QT_FFMPEG_DECODING_HW_DEVICE_TYPES to ",", Qt\'s value for none, before Qt Multimedia '
        "starts, so the backend decodes in software at some CPU cost. GStreamer streams are not "
        "affected.",
        "A value already set in the environment is kept, so hardware decoding can still be "
        "turned on. The media backend itself is not set: FFmpeg is Qt's default on every "
        "platform QGroundControl ships for.",
    ),
    include_paths=(
        "src/Utilities/Platform/Platform.cc",
        "src/VideoManager/GStreamer/README.md",
        "test/Utilities/Platform/PlatformTest.h",
        _PLATFORM_TEST,
    ),
    doc_rewrites=(
        (
            _PLATFORM_TEST,
            ((_PLATFORM_TEST_STDERR_CHECKS, _PLATFORM_TEST_STDERR_CHECKS_UPSTREAM),),
        ),
    ),
)

INITIAL_CONNECT_SKIP = PRSpec(
    branch="upstream-pr-initial-connect-skip",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(Vehicle): skip standard-modes request on replay links",
    commit_body=(
        "A log replay link has no vehicle to answer a request. The initial connect state "
        "machine still ran RequestStandardModes on one, so StandardModes sent REQUEST_MESSAGE "
        "for AVAILABLE_MODES into the replay. Only recorded AVAILABLE_MODES messages that "
        "arrived in time could complete that request. Otherwise the connect sequence waited for "
        "the request to fail.",
        "The state now has a skip predicate, which is true when the vehicle has no primary link "
        "or the primary link is a log replay. It does not use _shouldSkipForLinkType(), which "
        "also covers high latency: a high-latency link has a live vehicle whose modes must "
        "still be enumerated.",
        "On a log replay, StandardModes now takes the modes from the AVAILABLE_MODES messages in "
        "the log, once playback has read the complete list. So the name of a PX4 external mode "
        "in the log still shows. An AVAILABLE_MODES_MONITOR message in the log starts no "
        "request. As before, a seek past the list skips it.",
        "docs/en/initial-connect-state-machine-analysis.md now shows the skip in its state "
        "list, its skip and options sections, its quick skip matrix and its run matrix.",
    ),
    include_paths=(
        "src/Vehicle/InitialConnectStateMachine.h",
        "src/Vehicle/InitialConnectStateMachine.cc",
        "src/Vehicle/StandardModes.h",
        "src/Vehicle/StandardModes.cc",
        "docs/en/initial-connect-state-machine-analysis.md",
        "test/Vehicle/InitialConnectTest.h",
        "test/Vehicle/InitialConnectTest.cc",
    ),
)

MOCKLINK_BYTESSENT = PRSpec(
    branch="upstream-pr-mocklink-bytessent",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="feat(MockLink): emit bytesSent for parity with real links",
    commit_body=(
        "Every real link emits LinkInterface::bytesSent for the bytes it writes, and "
        "LinkManager connects that signal to MAVLinkProtocol::logSentBytes, which writes them "
        "to the telemetry log. MockLink did not emit it, so the telemetry log of a MockLink "
        "session held only the messages the mock vehicle sent.",
        "MockLink now emits bytesSent for the bytes QGroundControl writes to it, as the real "
        "links do.",
    ),
    include_paths=("src/Comms/MockLink/MockLink.cc",),
)

# Routing rule 1, a sibling like the ones above. The map's position tracker remembers that a first
# vehicle position arrived, so a test that waits on it alone can run before its own vehicle has a
# position. The camera then gets a NaN center, and the tests after it fail too. The marker label test also
# waits until both its vehicles are connected: one removed earlier warns about metadata it did not get, and
# the test then fails.
FLYVIEW_TEST_POSITION = PRSpec(
    branch="upstream-pr-flyview-test-position",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="test(FlyView): wait until the vehicles are ready",
    commit_body=(
        "MapPositionTracker::firstVehiclePositionReceived() stays true after the vehicle of an "
        "earlier test has gone. A test that waited only on it could run before its own vehicle "
        "had a position, and then aimed the camera at a NaN coordinate. The camera kept that "
        "NaN center, so the tests after it failed too.",
        "_testLoiterRadiusEdit, _testZoomToMissionFromVehicle and _testOverlappingMarkersPicker "
        "now also wait for a valid coordinate of their own vehicle. "
        "_testVehicleMarkerLabelsWithSeveralVehicles waits until both of its vehicles complete "
        "the initial connect: a vehicle removed while it still connects warns about the "
        "metadata it did not get, and the test's log check then fails.",
    ),
    include_paths=("test/QmlUITests/FlyViewGeoUITest.cc",),
)

# Routing rule 1, a sibling like the three above. A mission-visual delegate removed while its
# asynchronous Loader is still loading keeps the Loader alive with an invalid context, and the
# completed load then warns "Cannot create a component in an invalid context". The UI tests'
# strict log check failed on it intermittently. Upstream fixed the same race for the editors
# by loading them synchronously; the map visuals keep their asynchronous load.
MAP_VISUAL_LOADER = PRSpec(
    branch="upstream-pr-map-visual-loader",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(PlanView): stop mission map visual loads in removed delegates",
    commit_body=(
        "GeoMapMissionItems.qml loads the map visual of each mission item with an asynchronous "
        "Loader. A delegate removed while that load is pending keeps the Loader alive until "
        "deleteLater, with an invalid context. When the load completes, the Loader warns "
        '"Cannot create a component in an invalid context", and UI tests that fail on '
        "unexpected warnings failed now and then.",
        "The Loader now sets active to false in Component.onDestruction, so it ignores a load "
        "that completes later. The loads stay asynchronous.",
    ),
    include_paths=("src/GeoMap/GeoMapMissionItems.qml",),
)

# Routing rule 1, a sibling like the four above. On Windows libarchive decodes a narrow path with the
# C locale or the code page, so an archive did not open from, or unpack into, a folder whose name it
# cannot represent. The plugin installer's test for the same fault is in PLUGIN_SDK's test/PluginSystem.
COMPRESSION_PATHS = PRSpec(
    branch="upstream-pr-compression-paths",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(Compression): handle non-English paths on Windows",
    commit_body=(
        "On Windows libarchive decodes a narrow path with the C locale or the code page, not as "
        "UTF-8. QGroundControl gave libarchive the archive path, the output paths, symlink "
        "targets and match patterns in narrow form. An archive therefore did not open from a "
        "folder whose name the code page cannot represent, and did not unpack into one.",
        "On Windows QGClibarchive now uses libarchive's wide-character functions for all four. "
        "QGClibarchive::entryPathName() reads an entry name from its narrow form when that is "
        "valid UTF-8, and from its wide form otherwise. A symlink is written with the target "
        "that was checked for an escape from the output folder, not with libarchive's own "
        "decoding of it.",
        "On every platform, an entry with no readable name now fails the extraction with a "
        "warning.",
        "QGCCompressionTest adds tests for an archive in a folder with a non-ASCII name, for "
        "non-ASCII entry names and symlink targets, and for entries that try to leave the "
        "output folder. _testExtractArchiveToSymlinkedOutputPath now makes a real directory "
        "symlink on Windows, where QFile::link() makes a .lnk shortcut.",
    ),
    include_paths=(
        "src/Utilities/Compression/QGCArchiveFile.cc",
        "src/Utilities/Compression/QGClibarchive.cc",
        "src/Utilities/Compression/QGClibarchive.h",
        "test/Utilities/Compression/QGCCompressionTest.cc",
        "test/Utilities/Compression/QGCCompressionTest.h",
    ),
)

# Routing rule 1, a sibling like the ones above. `isLocalPath` rejected a Windows drive path such as
# `C:/x`, because QUrl reads `C:` as a one-letter URL scheme, so QGCArchiveModel refused a local
# archive on Windows. `toLocalPath` also passes a drive path through unchanged: QUrl lowercases the
# scheme, which turned `C:/x` into `c:/x`.
FILE_HELPER_DRIVE_PATHS = PRSpec(
    branch="upstream-pr-file-helper-drive-paths",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(FileHelper): treat Windows drive paths as local",
    commit_body=(
        'QUrl reads the "C:" of a Windows drive path such as C:/x as a one-letter URL scheme. '
        "QGCFileHelper::isLocalPath() therefore returned false for a drive path, so "
        "QGCArchiveModel refused a local archive on Windows. QGCFileHelper::toLocalPath() "
        "changed C:/x to c:/x, because QUrl lowercases the scheme.",
        "Both functions now treat a letter, a colon and a slash or backslash as a drive path, "
        "which is local and passes through unchanged. A string such as c:foo, with no "
        "separator, is still read as a URL. QGCFileHelperTest covers both functions with drive "
        "paths.",
    ),
    include_paths=(
        "src/Utilities/FileSystem/QGCFileHelper.cc",
        "src/Utilities/FileSystem/QGCFileHelper.h",
        "test/Utilities/FileSystem/QGCFileHelperTest.cc",
    ),
)

# Routing rule 1, a sibling like the ones above. The `.cmd` wrappers that Helpers.cmake writes held
# `\r\n`, which `file(WRITE)` turns into `\r\r\n` on Windows, so the unchanged-content check never
# matched and every configure rewrote them. Five CMake tests that need GCC or Clang now register only
# for those compilers, and `test_git_sparse_checkout.cmake` redirects to a plain path on Windows, where
# Git reads `file:///C:/...` as a POSIX path list.
CMAKE_TESTS_WINDOWS = PRSpec(
    branch="upstream-pr-cmake-tests-windows",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(CMake): make the CMake tests pass on Windows",
    commit_body=(
        "file(WRITE) writes in text mode on Windows, so each \\r\\n in the .cmd wrappers that "
        "Helpers.cmake writes became \\r\\r\\n on disk. The file never matched the content to "
        "write, so every configure rewrote the wrappers. The wrappers now use \\n, which Windows "
        "writes as \\r\\n.",
        "Coverage.cmake and Sanitizers.cmake support only GCC and Clang. The three contract "
        "tests and the two expected-failure tests that run their fixtures now register only for "
        "those compilers.",
        "Git for Windows reads the path in a file:///C:/... URL as a POSIX path list. On a "
        "Windows host test_git_sparse_checkout.cmake therefore redirects GitHub URLs to the "
        "plain sandbox path.",
    ),
    include_paths=(
        "cmake/Helpers.cmake",
        "cmake/tests/CMakeLists.txt",
        "cmake/tests/test_git_sparse_checkout.cmake",
    ),
)

# Routing rule 1, a sibling like the ones above. Five tests held expectations that are wrong on Windows.
# The geotag test compares paths that differ only in the drive letter's case, the platform test expects
# stderr variables that `Platform::initialize` sets on Unix only, the Bluetooth test allows Qt's Windows
# null-address warning, and the JSON audit gets the extended limit for its 93 s Windows Debug run. One
# UVC case records from a frame input. Qt's FFmpeg backend allows that and its Windows backend does not, so
# on Windows the case skips where Qt has no FFmpeg plugin.
TEST_WINDOWS_EXPECTATIONS = PRSpec(
    branch="upstream-pr-test-windows-expectations",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="test(Windows): correct five test expectations",
    commit_body=(
        "Five tests held expectations that are wrong on Windows:",
        "- GeoTagControllerTest compared paths that differ only in the case of the drive "
        "letter. It now upper-cases the drive letter on both sides.",
        "- PlatformTest expected QT_ASSUME_STDERR_HAS_CONSOLE and QT_FORCE_STDERR_LOGGING, "
        "which Platform::initialize() sets only on Unix other than Android. On other platforms "
        "it now expects both unset.",
        "- BluetoothWorkerTest ignores the warning that Qt's Windows Bluetooth backend logs for "
        "a controller with a null remote address, which these tests connect.",
        "- JsonResourceAuditTest parses every JSON resource once untranslated and once per "
        "translation. That takes about 93 s in a Windows Debug build, over the 60 s Unit limit, "
        "so the test gets the extended limit (180 s, 360 s with sanitizers) on every platform.",
        "- UVCCameraControllerTest::_testStartWhileRecordingIsRefused records from a frame "
        "input. Qt's FFmpeg backend can do that and its Windows Media Foundation backend "
        "cannot, so on Windows the test skips when Qt's FFmpeg media plugin is not installed.",
    ),
    include_paths=(
        "test/AnalyzeView/GeoTag/GeoTagControllerTest.cc",
        "test/Comms/Bluetooth/BluetoothWorkerTest.cc",
        "test/Utilities/Parsing/Json/CMakeLists.txt",
        _PLATFORM_TEST,
        "test/VideoManager/UVC/UVCCameraControllerTest.cc",
    ),
    doc_rewrites=((_PLATFORM_TEST, ((_PLATFORM_TEST_DECODER_CASE, ""),)),),
)

# Routing rule 1, a sibling like the ones above. `QGCFlickableScrollIndicator` divides by the content size, so
# a flickable with no content got an infinite height or width. A Debug Qt build then fails the assert
# `value < maximalPlusOne` in its numeric conversion, which a Windows test hit. It now uses 0 when the content
# size is not above 0. The test builds an empty `QGCFlickable` and checks that each indicator's long side is 0.
SCROLL_INDICATOR_EMPTY = PRSpec(
    branch="upstream-pr-scroll-indicator-empty",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(QmlControls): keep the scroll indicator finite on an empty flickable",
    commit_body=(
        "QGCFlickableScrollIndicator divides by the content height and width of its flickable. "
        "With no content the result is infinite, and a Debug build of Qt then fails the assert "
        '"value < maximalPlusOne" in its numeric conversion. A Windows test hit it.',
        "The indicator now uses 0 for its position and length when the content size is not "
        "above 0. QGCFlickableScrollIndicatorTest builds an empty QGCFlickable and checks that "
        "the long side of each indicator is 0.",
    ),
    include_paths=(
        "src/QmlControls/QGCFlickableScrollIndicator.qml",
        "test/QmlControls/QGCFlickableScrollIndicatorTest.cc",
        "test/QmlControls/QGCFlickableScrollIndicatorTest.h",
        "test/QmlControls/CMakeLists.txt",
    ),
)

# Routing rule 1, a sibling like the ones above. A Windows build tree has no GStreamer DLLs beside the test
# executable, so the GStreamer tests found them only through the caller's PATH. The SDK's libproxy GIO module
# also loads `pxbackend`, which the SDK keeps in `lib/libproxy`, so GStreamer logged a load failure and the
# tests failed. `add_qgc_test` now puts both SDK folders on each test's PATH on Windows.
GSTREAMER_TEST_PATH = PRSpec(
    branch="upstream-pr-gstreamer-test-path",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(CMake): put the GStreamer SDK on the test PATH on Windows",
    commit_body=(
        "Windows finds DLLs through PATH. An installed QGroundControl has the GStreamer DLLs "
        "beside it, but a build tree does not, so the GStreamer tests found them only when the "
        "caller's PATH held the SDK. The SDK's libproxy GIO module also loads pxbackend, which "
        "the SDK keeps in lib/libproxy. GStreamer logged the failed load, and the tests failed.",
        "On Windows add_qgc_test now prepends the SDK's bin and lib/libproxy folders to PATH "
        "through each test's ENVIRONMENT_MODIFICATION, before the modifications the test asks "
        "for.",
    ),
    include_paths=("cmake/QGCTest.cmake",),
)

# Routing rule 1, a sibling like the ones above. Three GPS tests held expectations that are wrong on Windows
# Debug. MSVC's checked iterators allocate a proxy for each container, so the no-allocation test allows
# allocations of the proxy's size where `_ITERATOR_DEBUG_LEVEL` is above 0. Qt's Debug build warns when
# `setProperty()` writes a read-only property, so the settings test writes through `QMetaProperty`. The NTRIP
# session test waits for the request before the server closes, because Windows drops a response after a reset.
GPS_TESTS_WINDOWS = PRSpec(
    branch="upstream-pr-gps-tests-windows",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="test(GPS): correct three expectations on Windows",
    commit_body=(
        "Three GPS tests held expectations that are wrong in a Windows Debug build:",
        "- MSVC's checked iterators allocate a proxy for each container, even an empty one. "
        "Where _ITERATOR_DEBUG_LEVEL is above 0, "
        "GPSProtocolRuntimeTest::_steadyStateDecodeDoesNotAllocate allows allocations of "
        "exactly the proxy's size.",
        "- A Debug build of Qt warns when setProperty() writes a read-only property, so "
        "GPSReceiverSettingsTest writes through QMetaProperty.",
        "- Closing a connection before its request arrives resets it, and Windows then drops "
        "the response. NTRIPHttpSessionTest::_retireFromDeliveryDetachesOwner waits for the "
        "request before the server writes its response and closes.",
    ),
    include_paths=(
        "test/GPS/Core/Protocols/GPSProtocolRuntimeTest.cc",
        "test/GPS/NTRIP/HTTP/NTRIPHttpSessionTest.cc",
        "test/GPS/Qml/GPSReceiverSettingsTest.cc",
    ),
)

# Routing rule 1, a sibling like the ones above. Windows reports a UDP port that another socket holds as
# access denied, not as in use, so the link manager test expects that error there. Windows also does not
# delete an open file, so the cache test closes the file it read before it removes the cache directory.
LINK_AND_CACHE_TESTS_WINDOWS = PRSpec(
    branch="upstream-pr-link-and-cache-tests-windows",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="test(Windows): fix the busy-port and cache file tests",
    commit_body=(
        "Windows reports a UDP port that another socket holds exclusively as access denied "
        "(WSAEACCES), not as in use. LinkManagerTest now expects SocketAccessError on Windows "
        "and AddressInUseError elsewhere.",
        "Windows does not delete a file that is open. "
        "ComponentInformationCacheTest::_basic_test now closes the file it read before it "
        "removes the cache folder, which the next test uses again.",
    ),
    include_paths=(
        "test/Comms/LinkManagerTest.cc",
        "test/Vehicle/ComponentInformation/ComponentInformationCacheTest.cc",
    ),
)

# Routing rule 1, a sibling like the ones above. On a slow machine the Plan panel tests used map items that
# QML was still creating, so `waitForItemCreation()` in the base class waits for them. Two clicks also depended
# on the window's size: one fence click missed the polygon in a narrow window, and one settings click was
# below a short window.
UI_TESTS_ITEM_READY = PRSpec(
    branch="upstream-pr-ui-tests-item-ready",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="test(QmlUITests): click only items that are ready and in view",
    commit_body=(
        "On a slow machine the Plan panel tests found map items that QML was still incubating. "
        "Such an item reports itself visible before its bindings, position and handlers are "
        "set, so a click on it did nothing. QmlUITestBase::waitForItemCreation() waits until "
        "the engine's incubation controller has no object left to incubate, and the Plan panel "
        "tests call it after they find an item.",
        "Two clicks also depended on the window size. In a narrow window a fixed azimuth led "
        "the fence click out of the polygon. The click point now lies halfway to the polygon's "
        "south-west corner, and the test checks that the polygon contains it. In a short window "
        "a settings button lay below the visible area, so TopLevelViewsTest scrolls it into "
        "view first.",
    ),
    include_paths=(
        "test/QmlUITests/QmlUITestBase.h",
        "test/QmlUITests/QmlUITestBase.cc",
        "test/QmlUITests/PlanPanelUITest.cc",
        "test/QmlUITests/TopLevelViewsTest.cc",
    ),
)

# Routing rule 1, a sibling like the ones above. A Windows Debug build needs two to three times the time limit
# for these UI tests, so more shards split them. `AppCloseWarningUITest` gets a higher limit instead, because
# one data-driven function takes most of its time and a shard cannot split a function.
#
# PLUGIN_SDK takes this CMakeLists.txt too and is not stacked with this spec. Each strips the other's lines.
UI_TEST_TIME_LIMITS = PRSpec(
    branch="upstream-pr-ui-test-time-limits",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="test(QmlUITests): fit slow UI tests into their time limits",
    commit_body=(
        "A Windows Debug build needs two to three times the time limit for some UI tests, so "
        "more shards split them: TopLevelViewsTest into 2, FlyViewGeoUITest into 4 and "
        "PlanPanelUITest into 15 instead of 3.",
        "AppCloseWarningUITest keeps its 5 shards, and its limit goes from 120 s to 240 s "
        "instead. One data-driven function takes most of its time, and a shard cannot split a "
        "function.",
    ),
    include_paths=("test/QmlUITests/CMakeLists.txt",),
    doc_rewrites=(
        (
            "test/QmlUITests/CMakeLists.txt",
            (
                (
                    "        ${CMAKE_CURRENT_SOURCE_DIR}/ToolDrawerEscapeUITest.cc\n"
                    "        ${CMAKE_CURRENT_SOURCE_DIR}/ToolDrawerEscapeUITest.h\n",
                    "",
                ),
                (
                    "add_qgc_test(ToolDrawerEscapeUITest LABELS Integration NoSanitizer TIMEOUT 120)\n",
                    "",
                ),
            ),
        ),
    ),
)

# Routing rule 1, a sibling like the ones above. QtGraphs divides by the span of an axis, and the PID tuning and
# terrain charts could set an axis whose min equals its max. The terrain chart could also start a line with a NaN
# point, which QtGraphs takes as it is. Both gave QPainterPath a coordinate that is not finite. A Debug Qt on
# Windows warns about it, and the UI tests then fail.
GRAPH_COORDINATES = PRSpec(
    branch="upstream-pr-graph-coordinates",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(QmlControls): give QtGraphs charts only finite coordinates",
    commit_body=(
        "QtGraphs divides by the span of an axis. The PID tuning chart could set an axis whose "
        "min equals its max, and so could the terrain chart in Plan View for a mission with no "
        "length or a single altitude. The terrain profile could also start a line with a NaN "
        "point, which QtGraphs takes as it is. Each gave QPainterPath a coordinate that is not "
        "finite. A Debug build of Qt on Windows warns about it, and the UI tests then fail on "
        "the warning.",
        "PIDTuning.qml now gives each axis a span, and its zoom keeps at least 0.1 s on screen. "
        "TerrainStatus.qml gives the altitude and distance axes a span when the mission has "
        "none. TerrainProfile drops the points before the first finite one in each line. "
        "MissionControllerTest::_testTerrainProfileSeries checks the series that TerrainProfile "
        "builds.",
    ),
    include_paths=(
        "src/PlanView/TerrainStatus.qml",
        "src/QmlControls/PIDTuning.qml",
        "src/QmlControls/TerrainProfile.cc",
        "test/MissionManager/MissionControllerTest.cc",
        "test/MissionManager/MissionControllerTest.h",
    ),
)

# Routing rule 1, a sibling like the ones above. The radar over video moved the label of a sensor with no reading
# by NaN, and scaled by 0/0 while the video had no size. A Debug Qt on Windows stops the process on either.
VIDEO_RADAR_FINITE = PRSpec(
    branch="upstream-pr-video-radar-finite",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(FlyView): keep the video radar transforms finite",
    commit_body=(
        "ProximityRadarVideoView moves the label of each sensor by its distance. A sensor with "
        "no reading reports NaN, so its hidden label got a NaN translation. The view also "
        "scaled by 0/0 while the video had no size. A Debug build of Qt on Windows stops the "
        "process on either.",
        "A sensor with no reading now gets an offset of 0, and the scale is 1 until the view "
        "has a size.",
    ),
    include_paths=("src/FlyView/ProximityRadarVideoView.qml",),
)

# Routing rule 1, a sibling like the ones above. A plan download can remove a waypoint marker while QML is still
# creating it. Its bindings then read ids that are already null, and each read logs a TypeError.
WAYPOINT_MARKER_REMOVAL = PRSpec(
    branch="upstream-pr-waypoint-marker-removal",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(GeoMap): guard a waypoint marker removed while it is created",
    commit_body=(
        "A plan download can remove a waypoint marker while QML is still creating it. The "
        "marker's bindings then read qgcPal and dropShadow after they became null, and each "
        "read logged a TypeError. The bindings now check for null, and use a transparent color "
        "or a length and scale of 0.",
    ),
    include_paths=("src/GeoMap/GeoMapWaypointItem.qml",),
)

# Routing rule 1, a sibling like the ones above. Qt hands an activity result to its listeners in
# order and stops at the first one that returns true. AndroidEvents registers first and returned
# true for every result, so the file dialog's listener, which registers later, never got its result.
ANDROID_ACTIVITY_RESULT = PRSpec(
    branch="upstream-pr-android-activity-result",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="fix(Android): pass activity results to later listeners",
    commit_body=(
        "Qt calls the activity result listeners in the order they registered and stops at the "
        "first one that returns true. AndroidEvents::handleActivityResult emitted its signal and "
        "returned true for every result. The Android file dialog registers its listener after "
        "that one, so a FileDialog or FolderDialog never received its result and could not be "
        "opened a second time.",
        "The handler now returns false, so Qt offers the result to the listeners after it. The "
        "activityResult signal is still emitted.",
    ),
    include_paths=("src/Android/AndroidEvents.cc",),
)

# Stock QGC gains a vehicle library (name, image, airframe, sensors, flight controller, notes),
# one `.vehicle` JSON file per vehicle under a new `Vehicles` save folder — routing rule 1, a
# stock-QGC capability with no plugin loaded. Builds up over several units
# (~/.claude/offtree/qgroundcontrol/plans/archive/vehicles.md); V1 only adds the save folder itself,
# mirroring the existing `missionDirectory` entries.
#
# Six of its files are also in PLUGIN_SDK, which is a sibling, not stacked with this spec:
# `src/CMakeLists.txt`, `test/CMakeLists.txt`, `src/AppSettings/CMakeLists.txt`,
# `SettingsPages.json`, `docs/en/SUMMARY.md` and the user guide's `settings_view.md`. A wholesale
# take pulls in PLUGIN_SDK's lines too (the Plugins page, its user guide entries and the plugin
# catalog's QML files), so doc_rewrites strip them, and PLUGIN_SDK strips this spec's lines in
# turn. PLUGIN_CATALOG strips this spec's SUMMARY.md line too.
VEHICLE_PROFILES = PRSpec(
    branch="upstream-pr-vehicle-profiles",
    source_ref="upstream/master",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="feat(VehicleProfile): add a vehicle library and Settings page",
    commit_body=(
        "QGroundControl knows only the vehicle that is connected. This adds a library of the "
        "vehicles a user owns, kept as one .vehicle JSON file per vehicle in a new Vehicles "
        "folder under the save path. A profile records the name, manufacturer, model, vehicle "
        "type, weight, payload, flight time, registration and serial numbers, batteries, "
        "sensors, flight controller, notes and an image.",
        "VehicleProfile owns the file format: parsing, writing and the image import rule. The "
        "file holds the image itself, and an image with a long edge over 2048 px is scaled "
        "down. VehicleProfileManager loads every file in the folder, creates, saves and deletes "
        "files, writes each save atomically, and reloads the list when a file changes outside "
        "QGroundControl. It follows a change of the save path at runtime.",
        "A new Vehicles page in Settings lists the vehicles and edits each one. While a vehicle is "
        "connected, the editor's Fill from Connected Vehicle button copies its type, firmware and "
        "firmware version into the form.",
    ),
    include_paths=(
        "src/Settings/AppSettings.h",
        "src/Settings/AppSettings.cc",
        "test/Settings/AppSettingsTest.h",
        "test/Settings/AppSettingsTest.cc",
        "src/VehicleProfile/VehicleProfile.h",
        "src/VehicleProfile/VehicleProfile.cc",
        "src/VehicleProfile/CMakeLists.txt",
        "src/VehicleProfile/VehicleProfileEntry.h",
        "src/VehicleProfile/VehicleProfileEntry.cc",
        "src/VehicleProfile/VehicleProfileManager.h",
        "src/VehicleProfile/VehicleProfileManager.cc",
        "test/VehicleProfile/VehicleProfileTest.h",
        "test/VehicleProfile/VehicleProfileTest.cc",
        "test/VehicleProfile/VehicleProfileManagerTest.h",
        "test/VehicleProfile/VehicleProfileManagerTest.cc",
        "test/VehicleProfile/CMakeLists.txt",
        "src/CMakeLists.txt",
        "test/CMakeLists.txt",
        "src/AppSettings/VehicleProfileSettings.qml",
        "src/AppSettings/pages/SettingsPages.json",
        "src/AppSettings/CMakeLists.txt",
        "test/VehicleProfile/VehicleProfileSettingsUITest.h",
        "test/VehicleProfile/VehicleProfileSettingsUITest.cc",
        "docs/en/qgc-user-guide/settings_view/vehicles.md",
        "docs/en/qgc-user-guide/settings_view/settings_view.md",
        "docs/en/SUMMARY.md",
    ),
    doc_rewrites=(
        (
            "docs/en/SUMMARY.md",
            ((_PLUGINS_SUMMARY_LINE + _CATALOG_SUMMARY_LINE, ""),),
        ),
        (
            "docs/en/qgc-user-guide/settings_view/settings_view.md",
            ((_PLUGINS_SETTINGS_VIEW_ENTRY, ""),),
        ),
        (
            "src/CMakeLists.txt",
            (
                (
                    "# PluginAPI after MAVLink: its mavlink BUILD_INTERFACE include dir (QO1) reads\n"
                    "# QGC_MAVLINK_INCLUDE_DIRS, which MAVLink's CMakeLists.txt sets.\n"
                    "add_subdirectory(PluginAPI)\n"
                    "add_subdirectory(PluginSystem)\n",
                    "",
                ),
            ),
        ),
        ("test/CMakeLists.txt", (("add_subdirectory(PluginSystem)\n", ""),)),
        (
            "src/AppSettings/CMakeLists.txt",
            (
                ("        PluginSettings.qml\n", ""),
                (
                    "        PluginCatalogBrowse.qml\n"
                    "        PluginCatalogInstalledExtras.qml\n"
                    "        PluginCatalogInstaller.qml\n"
                    "        PluginCatalogUpdateButton.qml\n",
                    "",
                ),
            ),
        ),
        (
            "src/AppSettings/pages/SettingsPages.json",
            (
                (
                    "        {\n"
                    '            "name": "Plugins",\n'
                    '            "qml": "PluginSettings.qml",\n'
                    + _PLUGINS_PAGE_SECTIONS
                    + "        },\n",
                    "",
                ),
            ),
        ),
    ),
)

# A catalog of installable plugins: the Plugins page reads one JSON index and installs or updates
# from it — routing rule 2, generic plugin infrastructure with no plugin named. Builds up over
# several units (~/.claude/offtree/qgroundcontrol/plans/archive/plugin-catalog.md): U1 the parser,
# U3 PluginCatalogManager and the catalogUrl setting.
#
# Stacked on PLUGIN_SDK because later units edit files that spec owns (PluginSettings.qml,
# PluginInstaller, QGCPluginManager, PluginSettings, src/PluginSystem/CMakeLists.txt); stacking
# takes those whole. PLUGIN_SDK takes src/PluginSystem whole too, so it deletes this spec's new
# files and strips their CMake lines and the catalog-only lines in QGCPluginLoader and
# PluginSettings, and this spec brings them back.
PLUGIN_CATALOG = PRSpec(
    branch="upstream-pr-plugin-catalog",
    source_ref="upstream-pr-plugin-sdk",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="feat(PluginSystem): add a catalog for browsing and installing plugins",
    commit_body=(
        "Plugins could be installed only from a package file the user picked. This adds a "
        "catalog: an index.json file that lists plugins, their versions and a package for each "
        "platform, read from the address in the new catalogUrl setting. An empty address turns "
        "the catalog off.",
        "PluginCatalog parses the index (schema version 1) and ignores fields it does not know. "
        "PluginCatalogManager reads the index, downloads a package to a temporary folder, and "
        "checks it against the SHA-256 and size in the index. The package's qgcplugin.json must "
        "declare the id, version and tier of the entry. Only then does the manager give the "
        "package to QGCPluginManager, which installs a new plugin or stages the update of an "
        "installed one.",
        "An index or package URL must use https or be local. A remote index cannot name a local "
        "package, so it cannot point the installer at a file on this machine.",
        "The Plugins page in Settings gains Installed and Browse sections. Browse lists the "
        "plugins in the catalog and installs or updates one after the user confirms. The "
        "settings page generator gains a sections key, which a hand-written page uses to list "
        "its sidebar sections.",
    ),
    include_paths=(
        "src/PluginSystem/PluginCatalog.h",
        "src/PluginSystem/PluginCatalog.cc",
        "src/PluginSystem/CMakeLists.txt",
        "test/PluginSystem/PluginCatalogTest.h",
        "test/PluginSystem/PluginCatalogTest.cc",
        "test/PluginSystem/CMakeLists.txt",
        "src/PluginSystem/PluginCatalogManager.h",
        "src/PluginSystem/PluginCatalogManager.cc",
        "test/PluginSystem/PluginCatalogManagerTest.h",
        "test/PluginSystem/PluginCatalogManagerTest.cc",
        # PLUGIN_SDK strips the catalog's lines from these; taking them whole restores them.
        "src/PluginSystem/QGCPluginLoader.h",
        "src/PluginSystem/QGCPluginLoader.cc",
        "src/PluginSystem/QGCPluginManager.h",
        "src/Settings/PluginSettings.h",
        "src/Settings/PluginSettings.cc",
        "src/Settings/Plugin.SettingsGroup.json",
        # The catalog UI. PLUGIN_SDK strips the three lines in PluginSettings.qml that
        # instantiate it and the three CMake lines that register it; taking both files whole
        # restores them.
        "src/AppSettings/PluginCatalogBrowse.qml",
        "src/AppSettings/PluginCatalogInstalledExtras.qml",
        "src/AppSettings/PluginCatalogInstaller.qml",
        "src/AppSettings/PluginCatalogUpdateButton.qml",
        "src/AppSettings/PluginSettings.qml",
        "src/AppSettings/CMakeLists.txt",
        # The Plugins page's Installed / Browse sidebar sections: the generator's 'sections'
        # key for a hand-written page, and the entry that uses it. PLUGIN_SDK strips them.
        "src/AppSettings/pages/SettingsPages.json",
        "tools/generators/settings_qml/emit.py",
        "tools/generators/settings_qml/model.py",
        "tools/generators/settings_qml/README.md",
        "tools/tests/test_settings_qml_generator.py",
        "docs/en/qgc-dev-guide/views/settings_generation.md",
        # User and developer docs for the catalog. PLUGIN_SDK strips the catalog's lines from
        # the four it also takes; taking them whole restores them.
        "docs/en/qgc-user-guide/settings_view/plugin_catalog.md",
        "docs/en/qgc-user-guide/settings_view/plugins.md",
        "docs/en/SUMMARY.md",
        "src/PluginSystem/README.md",
        "plugins/README.md",
    ),
    # These are taken whole from mainline, where VEHICLE_PROFILES' page is also registered;
    # that page is not on this branch.
    doc_rewrites=(
        ("src/AppSettings/CMakeLists.txt", (("        VehicleProfileSettings.qml\n", ""),)),
        (
            "src/AppSettings/pages/SettingsPages.json",
            (
                (
                    "        {\n"
                    '            "name": "Vehicles",\n'
                    '            "qml": "VehicleProfileSettings.qml",\n'
                    '            "icon": "qrc:/InstrumentValueIcons/drone.svg"\n'
                    "        },\n",
                    "",
                ),
            ),
        ),
        ("docs/en/SUMMARY.md", ((_VEHICLES_SUMMARY_LINE, ""),)),
        # PLUGIN_SDK's upstream wording for the two READMEs, which this spec takes back whole.
        ("plugins/README.md", _PLUGINS_README_REWRITES),
        ("src/PluginSystem/README.md", _PLUGIN_SYSTEM_README_REWRITES),
    ),
    # The QML singleton and the setting it reads: whatever binds to either is catalog code
    # and must ship here.
    seam_tokens=("PluginCatalogManager", "catalogUrl"),
    seam_exempt=("tools/derive_pr_branch.py",),
)

# Routing rule 1. The GeoTag page read only flight logs from the vehicle (`.ulg`, `.bin`). `TLogParser`
# reads the camera captures from a telemetry log, and `GeoTagData` gains each time of the capture on its own.
# It needs nothing from REPLAY_FIDELITY and shares no file with it. It is stacked there because PLUGIN_SDK
# needs both, and a spec has one source_ref.
GEOTAG_TLOG = PRSpec(
    branch="upstream-pr-geotag-tlog",
    source_ref="upstream-pr-replay-fidelity",
    mainline_ref="plugin-infrastructure-with-qdrive",
    commit_subject="feat(AnalyzeView): geotag images from a telemetry log",
    commit_body=(
        "The GeoTag page now accepts a .tlog as its log, so images can be tagged without the "
        "flight log from the vehicle. It reads CAMERA_IMAGE_CAPTURED, or CAMERA_FEEDBACK when the "
        "log holds no CAMERA_IMAGE_CAPTURED. The capture time is time_utc, or the time of the "
        "record when time_utc is 0. A repeat of a capture, with the same image index and capture "
        "time, counts once, and a failed capture is left out.",
        "GeoTagData also holds each time on its own, empty when the log has none: timeSinceBootMs, "
        "utcTimeUSecs, and recordTimeUSecs, the time at which a telemetry log recorded the message. "
        "componentId is the MAVLink component that reported the capture. The page still matches "
        "images in whole seconds.",
    ),
    include_paths=(
        "docs/en/qgc-user-guide/analyze_view/geotag_images.md",
        "src/AnalyzeView/GeoTag/CMakeLists.txt",
        "src/AnalyzeView/GeoTag/DataFlashParser.cc",
        "src/AnalyzeView/GeoTag/GeoTagController.cc",
        "src/AnalyzeView/GeoTag/GeoTagData.h",
        "src/AnalyzeView/GeoTag/GeoTagPage.qml",
        "src/AnalyzeView/GeoTag/TLogParser.cc",
        "src/AnalyzeView/GeoTag/TLogParser.h",
        "src/AnalyzeView/GeoTag/ULogParser.cc",
        "test/AnalyzeView/GeoTag/CMakeLists.txt",
        "test/AnalyzeView/GeoTag/DataFlashParserTest.cc",
        "test/AnalyzeView/GeoTag/DataFlashParserTest.h",
        "test/AnalyzeView/GeoTag/TLogParserTest.cc",
        "test/AnalyzeView/GeoTag/TLogParserTest.h",
        "test/AnalyzeView/GeoTag/ULogParserTest.cc",
        "test/AnalyzeView/GeoTag/ULogParserTest.h",
    ),
)

SPECS: dict[str, PRSpec] = {
    "plugin-sdk": PLUGIN_SDK,
    "plugin-catalog": PLUGIN_CATALOG,
    "replay-fidelity": REPLAY_FIDELITY,
    "gstreamer-rpath": GSTREAMER_RPATH,
    "media-backend": MEDIA_BACKEND,
    "initial-connect-skip": INITIAL_CONNECT_SKIP,
    "mocklink-bytessent": MOCKLINK_BYTESSENT,
    "flyview-test-position": FLYVIEW_TEST_POSITION,
    "map-visual-loader": MAP_VISUAL_LOADER,
    "compression-paths": COMPRESSION_PATHS,
    "file-helper-drive-paths": FILE_HELPER_DRIVE_PATHS,
    "cmake-tests-windows": CMAKE_TESTS_WINDOWS,
    "test-windows-expectations": TEST_WINDOWS_EXPECTATIONS,
    "scroll-indicator-empty": SCROLL_INDICATOR_EMPTY,
    "gstreamer-test-path": GSTREAMER_TEST_PATH,
    "gps-tests-windows": GPS_TESTS_WINDOWS,
    "link-and-cache-tests-windows": LINK_AND_CACHE_TESTS_WINDOWS,
    "ui-tests-item-ready": UI_TESTS_ITEM_READY,
    "ui-test-time-limits": UI_TEST_TIME_LIMITS,
    "graph-coordinates": GRAPH_COORDINATES,
    "video-radar-finite": VIDEO_RADAR_FINITE,
    "waypoint-marker-removal": WAYPOINT_MARKER_REMOVAL,
    "android-activity-result": ANDROID_ACTIVITY_RESULT,
    "vehicle-profiles": VEHICLE_PROFILES,
    "geotag-tlog": GEOTAG_TLOG,
}


def _run(repo_root: Path, *args: str) -> None:
    log_info(" ".join(args))
    result = run_git(*args, cwd=repo_root)
    if result.returncode != 0:
        log_error(result.stderr.strip() or result.stdout.strip())
        raise SystemExit(1)


def _commit_in_groups(spec: PRSpec, repo_root: Path) -> None:
    """Commit the staged derivation as the spec's declared series instead of one commit.

    `git commit -- <paths>` commits only those paths from the index, so the groups peel the
    staged tree apart in declared order. __post_init__ has already proven the groups
    partition include_paths + patch_paths exactly, so nothing can be stranded — but a group
    can still be legitimately empty (a path whose mainline content matches the branch base),
    and an empty commit would be noise, so those are skipped.

    The residual sweep at the end is not a fallback for a bad partition; it catches the
    delete_paths, which are not part of the partition and are no-ops on a branch cut from
    upstream/master unless an include path dragged one in.
    """
    for subject, paths in spec.commit_groups:
        staged = run_git("diff", "--cached", "--name-only", "--", *paths, cwd=repo_root)
        if staged.returncode != 0:
            log_error(staged.stderr.strip())
            raise SystemExit(1)
        if not staged.stdout.strip():
            log_info(f"No content for commit group '{subject}' — skipping")
            continue
        _run(repo_root, "commit", "-m", subject, "--", *paths)

    residual = run_git("diff", "--cached", "--name-only", cwd=repo_root)
    if residual.returncode == 0 and residual.stdout.strip():
        _run(repo_root, "commit", "-m", "chore: drop fork-only paths")


def commit_message(spec: PRSpec) -> str:
    """The single-commit message: `commit_subject`, a blank line, then `commit_body` wrapped at 72.

    Paragraphs are separated by a blank line, except consecutive bullets."""
    message = spec.commit_subject
    previous_bullet = False
    for paragraph in spec.commit_body:
        bullet = paragraph.startswith("- ")
        message += "\n" if (bullet and previous_bullet) else "\n\n"
        message += textwrap.fill(
            " ".join(paragraph.split()),
            width=72,
            subsequent_indent="  " if bullet else "",
            break_long_words=False,
            break_on_hyphens=False,
        )
        previous_bullet = bullet
    return message


def derive(spec: PRSpec, repo_root: Path) -> None:
    starting_branch = run_git("symbolic-ref", "--short", "HEAD", cwd=repo_root).stdout.strip()

    log_info(f"Deriving '{spec.branch}' from '{spec.source_ref}'")
    if starting_branch == spec.branch:
        # branch -f refuses to move a branch checked out in this worktree; step off it
        # first so re-derivation works without a manual `git checkout` in between runs.
        _run(repo_root, "checkout", spec.mainline_ref)
        starting_branch = spec.mainline_ref
    _run(repo_root, "branch", "-f", spec.branch, spec.source_ref)
    _run(repo_root, "checkout", spec.branch)

    for path in spec.include_paths:
        _run(repo_root, "checkout", spec.mainline_ref, "--", path)

    for path in spec.patch_paths:
        diff = run_git("diff", spec.source_ref, spec.mainline_ref, "--", path, cwd=repo_root)
        if diff.returncode != 0:
            log_error(diff.stderr.strip())
            raise SystemExit(1)
        if not diff.stdout.strip():
            log_info(f"No fork delta on '{path}', nothing to patch")
            continue
        apply_result = run_captured(
            ["git", "apply", "--whitespace=nowarn", "-"],
            cwd=repo_root,
            input_text=diff.stdout,
        )
        if apply_result.returncode != 0:
            log_error(f"Patch for '{path}' failed to apply: {apply_result.stderr.strip()}")
            raise SystemExit(1)
        _run(repo_root, "add", path)

    for path in spec.delete_paths:
        target = repo_root / path
        if not target.exists():
            continue
        _run(repo_root, "rm", "-rf", "--ignore-unmatch", path)

    for rel_path, rewrites in spec.doc_rewrites:
        file_path = repo_root / rel_path
        text = file_path.read_text(encoding="utf-8")
        for old, new in rewrites:
            if old not in text:
                log_error(f"Expected rewrite text not found in {rel_path}: {old!r}")
                raise SystemExit(1)
            text = text.replace(old, new)
        file_path.write_text(text, encoding="utf-8")
        _run(repo_root, "add", rel_path)

    if spec.commit_groups:
        _commit_in_groups(spec, repo_root)
    else:
        _run(repo_root, "commit", "-m", commit_message(spec))
    log_ok(
        f"'{spec.branch}' derived at {run_git('rev-parse', 'HEAD', cwd=repo_root).stdout.strip()}"
    )

    # Leave the worktree back where it started so a later re-derivation of the same spec
    # doesn't hit "cannot force update the branch used by worktree".
    _run(repo_root, "checkout", starting_branch)


def _tracked_files(ref: str, path: str, repo_root: Path) -> list[str]:
    result = run_git("ls-tree", "-r", "--name-only", ref, "--", path, cwd=repo_root)
    return result.stdout.split() if result.returncode == 0 else []


def _blob(ref: str, path: str, repo_root: Path) -> str | None:
    result = run_git("rev-parse", f"{ref}:{path}", cwd=repo_root)
    return result.stdout.strip() if result.returncode == 0 else None


def check_source_reverts(spec: PRSpec, repo_root: Path) -> bool:
    """Report include paths where a wholesale checkout would revert upstream work.

    `derive()` takes each include path wholesale from mainline, which is sound only while
    mainline already carries everything upstream has for that path. The moment upstream
    moves ahead — it lands a fix the fork has not merged — the checkout silently *reverts*
    it. Nothing else catches this: reverting a fix still compiles and still passes the
    fork's own tests, so a green build is no evidence at all.

    Measured against `spec.upstream_ref`, never `source_ref` — see that field's docstring
    for why the distinction is load-bearing for a stacked spec.

    Non-fatal by default, since a fork mainline is routinely behind upstream mid-stream.
    It must read clean before the PRs are opened, which is what --submission-check gates.
    """
    reverted: list[tuple[str, str]] = []
    for include in spec.include_paths:
        for path in _tracked_files(spec.upstream_ref, include, repo_root):
            upstream_blob = _blob(spec.upstream_ref, path, repo_root)
            if upstream_blob is None or upstream_blob == _blob(spec.mainline_ref, path, repo_root):
                continue
            # Blobs differ — but that is only a revert if upstream carries commits for
            # this path that mainline lacks. (A file mainline simply moved ahead on is
            # fine; that is the derivation working as intended.)
            log = run_git(
                "log",
                "--oneline",
                f"{spec.mainline_ref}..{spec.upstream_ref}",
                "--",
                path,
                cwd=repo_root,
            )
            if log.returncode == 0 and log.stdout.strip():
                reverted.append((path, log.stdout.strip().splitlines()[0]))

    if reverted:
        log_error(
            f"{len(reverted)} include path(s) would REVERT commits reachable from "
            f"'{spec.upstream_ref}' that '{spec.mainline_ref}' does not carry. Merge them "
            f"into mainline and re-derive before opening the PR:"
        )
        for path, commit in reverted:
            log_error(f"    {path}  — drops {commit}")
        return False

    log_ok(f"no include path reverts '{spec.upstream_ref}'")
    return True


def check_seam_consumers(spec: PRSpec, repo_root: Path) -> bool:
    """Every base-app consumer of a seam token must ship in the same PR.

    The failure this prevents is a branch that builds and tests green while the feature it
    advertises is unreachable — the seam's readers left behind on mainline.
    """
    if not spec.seam_tokens:
        return True

    skip = spec.include_paths + spec.patch_paths + spec.delete_paths + spec.seam_exempt
    missing: list[tuple[str, str]] = []
    for token in spec.seam_tokens:
        grep = run_git("grep", "-lI", token, spec.mainline_ref, cwd=repo_root)
        # git grep: 1 == no matches (fine), anything else == the search never ran. Treating
        # those alike would let this check go silently blind and report a clean pass.
        if grep.returncode == 1:
            continue
        if grep.returncode != 0:
            log_error(f"git grep for '{token}' failed: {grep.stderr.strip()}")
            return False
        for line in grep.stdout.splitlines():
            path = line.split(":", 1)[1] if ":" in line else line
            if any(path == p or path.startswith(f"{p}/") for p in skip):
                continue
            missing.append((path, token))

    if missing:
        log_error(
            f"{len(missing)} base-app consumer(s) of a seam this PR ships are not in "
            f"include_paths — the seam would be inert on '{spec.branch}':"
        )
        for path, token in missing:
            log_error(f"    {path}  (reads {token})")
        return False

    log_ok("every seam consumer is included")
    return True


def verify(spec: PRSpec, repo_root: Path, submission_check: bool = False) -> bool:
    log_info(f"Verifying '{spec.branch}'")
    ok = True

    ls_tree = run_git("ls-tree", "-r", "--name-only", spec.branch, cwd=repo_root)
    tracked = ls_tree.stdout.splitlines()

    for path in spec.delete_paths:
        if any(f == path or f.startswith(f"{path}/") for f in tracked):
            log_error(f"'{path}' still tracked on '{spec.branch}'")
            ok = False

    # Scoped to the paths this derivation actually contributed — the whole branch also
    # carries unrelated pre-existing upstream content (e.g. upstream's own AGENTS.md),
    # which is not this check's concern.
    scanned_paths = spec.include_paths + spec.patch_paths
    for term in spec.forbidden_terms:
        grep = run_git("grep", "-liI", term, spec.branch, "--", *scanned_paths, cwd=repo_root)
        if grep.returncode == 0 and grep.stdout.strip():
            log_error(f"Forbidden term '{term}' found in: {grep.stdout.strip()}")
            ok = False

    if not check_seam_consumers(spec, repo_root):
        ok = False

    # Advisory unless --submission-check: mainline being behind upstream is a normal
    # mid-stream state, but it must be resolved before the branch is sent anywhere.
    if not check_source_reverts(spec, repo_root) and submission_check:
        ok = False

    if ok:
        log_ok(f"'{spec.branch}' passes structural checks")
    return ok


def main() -> int:
    # changed_specs.py, which picks the specs to derive again, does not compare this function.
    # Code that changes what a derive produces belongs in derive().
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pr", choices=sorted(SPECS), help="Which PR spec to derive/verify")
    parser.add_argument(
        "--verify-only",
        action="store_true",
        help="Skip derivation, only verify the existing branch",
    )
    parser.add_argument(
        "--submission-check",
        action="store_true",
        help="Treat an upstream-revert report as fatal — run this before opening the PR",
    )
    parser.add_argument(
        "--mainline",
        help="Take content from this branch instead of the spec's mainline_ref, for fixes "
        "committed on a branch that has not landed yet",
    )
    args = parser.parse_args()

    spec = SPECS[args.pr]
    repo_root = find_repo_root(Path(__file__).parent)
    if args.mainline:
        # Checked here, because derive() moves the PR branch before it first reads this ref.
        ref = f"refs/heads/{args.mainline}"
        if run_git("show-ref", "--verify", "--quiet", ref, cwd=repo_root).returncode != 0:
            parser.error(f"--mainline: no local branch '{args.mainline}'")
        spec = replace(spec, mainline_ref=args.mainline)

    if not args.verify_only:
        derive(spec, repo_root)

    return 0 if verify(spec, repo_root, submission_check=args.submission_check) else 1


if __name__ == "__main__":
    sys.exit(main())
