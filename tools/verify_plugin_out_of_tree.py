#!/usr/bin/env python3
"""Verify that a QGroundControl plugin builds, tests and lints against the published SDK alone.

The question this answers is the only one that matters for a released plugin: does it
still work when there is no QGroundControl source tree anywhere near it? The two arms are
indistinguishable at runtime — a plugin loads into the host's QQmlEngine either way — so a
stray host-tree include or an `import QGroundControl.Controls` compiles and renders
perfectly in the in-tree dev loop and fails only once someone else builds it.

The tool is plugin-agnostic: everything specific to a plugin lives in its own
`plugin-verify.json` manifest. This file validates that manifest itself, in full, with no
third-party dependency; `plugin-verify.schema.json` beside it states the same contract in a
form an editor or a CI hook can read, and is never the only thing enforcing it.

Every axis is claimed or explicitly declared N/A. A manifest with an unknown key, a
missing key, or an axis that resolves to zero work is an error — never a silent skip,
because a gate that degrades to a pass is worse than no gate. The build-marker check is
the one exception to the manifest: it is a single SDK-wide invariant with nothing
per-plugin to declare, so it always runs and cannot be opted out of.

Isolation is from QGC source *and* from the developer's Qt install. `qmllint --bare`
plus the tool-published allowlists below are what make the second half true: a dependency
on a Qt module the SDK does not guarantee fails here, not three weeks later in someone
else's leaner Qt. The allowlists are data this tool ships and versions — the local Qt
install's contents are deliberately not the source of truth for "guaranteed".

Stdlib only, one file plus its schema and the sibling _bootstrap.py and pack_plugin.py: it
installs into the SDK package and must run from an unpacked zip that contains no QGC checkout
and no `tools/` package.

Runs on macOS, Linux and Windows. On Windows run it from a shell where the MSVC toolchain is
on PATH (a `vcvars64` shell): the build needs `cl`, and the build-marker axis reads the
plugin's exports with `dumpbin`. A missing `dumpbin` fails the gate before anything builds.

An SDK that records an `android-*` platform key makes this a cross-build. `--qt-root` then
names the Android Qt kit and `--host-qt-root` the host's desktop kit of the same version, which
supplies `qmllint` and `QT_HOST_PATH`. The NDK comes from `ANDROID_NDK_ROOT`; its `llvm-nm`
reads the symbols. The tests are Android binaries the host cannot run, so that axis reports
N/A. An ELF axis checks the built library's machine, its Android mark and its 16 KB `PT_LOAD`
alignment, through `pack_plugin.py`, which sits beside this file in the SDK.

Usage:
    python3 verify_plugin_out_of_tree.py <plugin-dir> [--sdk <prefix>] [--build-dir <dir>]
        [--qt-root <dir>] [--host-qt-root <dir>] [--work <dir>] [--parallel <n>]
        [--deploy] [--keep] [--report-json <file>]
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ElementTree
from dataclasses import dataclass, field
from pathlib import Path, PurePath
from typing import TYPE_CHECKING

import _bootstrap as _bootstrap
import pack_plugin

if TYPE_CHECKING:
    from collections.abc import Callable, Iterable, Sequence

MANIFEST_FILENAME = "plugin-verify.json"

# Directory names never descended into, and only at the plugin root: the gate builds inside
# the very tree it inspects, and a plugin's own git dir is not part of what it ships.
# Anchored, never matched by name at any depth — a bare `build` exclusion would quietly
# drop a real source directory that happened to be named build/, and the gate would then be
# inspecting a plugin that is not the one that ships.
_EXCLUDED_DIR_NAMES = frozenset({".git", "build"})


def _is_excluded_dir(name: str) -> bool:
    return name in _EXCLUDED_DIR_NAMES or name.startswith("build-")


def _prune_top_level(base: Path, dirpath: str, dirnames: list[str]) -> None:
    """os.walk filter: drop the excluded directories, but only where they sit at the root."""
    if Path(dirpath).resolve() == base:
        dirnames[:] = [name for name in dirnames if not _is_excluded_dir(name)]


# --- The guaranteed sets (Pillar 4) ----------------------------------------------------
#
# "Guaranteed" means: present in every environment that builds and runs QGroundControl,
# and therefore safe for a plugin to depend on. It is a promise this tool publishes, not
# an observation of whatever Qt happens to be installed on the machine running it — which
# is exactly why a Qt5Compat.GraphicalEffects dependency once passed a local green run and
# failed only in CI, where that module isn't installed.

# Mirrors the COMPONENTS and OPTIONAL_COMPONENTS blocks of the host's root CMakeLists.txt.
# The tool cannot read that file (it runs from a zip with no checkout), so this is a
# deliberate second copy — kept honest by a unit test that diffs the two whenever the repo
# is present. The optional ones are included because "optional" there means the *host* can
# build without them, not that a Qt install might lack them: every one comes from qtbase,
# qtdeclarative, or a module .github/build-config.json installs. Qt5Compat, Charts,
# WebEngine and the rest appear in neither block, which is what makes them catchable.
GUARANTEED_QT_COMPONENTS = frozenset(
    {
        "Bluetooth",
        "Concurrent",
        "Core",
        "Graphs",
        "Gui",
        "HttpServer",
        "LinguistTools",
        "Multimedia",
        "MultimediaPrivate",
        "MultimediaQuickPrivate",
        "Network",
        "OpenGL",
        "Positioning",
        "Qml",
        "QmlIntegration",
        "Quick",
        "Quick3D",
        "QuickControls2",
        "QuickTest",
        "QuickVectorImage",
        "QuickWidgets",
        "Sensors",
        "SerialPort",
        "Sql",
        "StateMachine",
        "Svg",
        "Test",
        "TextToSpeech",
        "Xml",
    }
)

# Top-level entries under <qt>/qml staged onto the lint import path: the QML modules that
# ship with a base Qt install, plus those the host's CI Qt adds (.github/build-config.json,
# `qt.modules`). Everything else in the developer's Qt — Qt5Compat, QtCharts, QtWebView,
# … — is deliberately absent, so importing it fails here rather than in CI.
GUARANTEED_QML_MODULES = (
    "QML",
    "Qt",
    "QtCore",
    "QtGraphs",
    "QtMultimedia",
    "QtPositioning",
    "QtQml",
    "QtQuick",
    "QtQuick3D",
    "QtScxml",
    "QtSensors",
    "QtTextToSpeech",
    "QtWebSockets",
)

# Not modules, but qmllint resolves nothing at all without them under --bare.
GUARANTEED_QML_SUPPORT_FILES = ("builtins.qmltypes", "jsroot.qmltypes")

# Negative control 2's fixture reaches this type: a real host control that the published
# QML module deliberately does not export. Embedded here rather than in a manifest — the
# published subset is one SDK-wide fact, identical for every plugin.
UNPUBLISHED_TYPE_FIXTURE = "ToolStrip"

# Negative control 3 injects this import: a base QGroundControl QML module that a plugin
# may never reach into, and that the packaged SDK does not carry.
BASE_MODULE_REACH_IMPORT = "QGroundControl.Controls"

# The one resource prefix a plugin's QML may ship under. Sibling components resolve by
# same-directory lookup at runtime, so every .qml has to land in the same flat prefix.
QML_RESOURCE_PREFIX = "/qml"


# Why the forbidden-symbol axis has nothing to check on Windows, stated once for the run
# output and the tests.
FORBIDDEN_SYMBOLS_NA_ON_WINDOWS = (
    "MSVC resolves every import at link time, so a call into QGroundControl's own symbols "
    "already fails the link; there is no load-time undefined symbol left to find"
)


class GateError(Exception):
    """A gate failure: the plugin, or the gate's own instrumentation, is not sound."""


class ManifestError(GateError):
    """The manifest does not describe every axis exactly once."""


# --- Manifest ---------------------------------------------------------------------------


@dataclass(frozen=True)
class TriageEntry:
    """One accepted qmllint diagnostic, with the reason it is accepted."""

    pattern: str
    reason: str


@dataclass(frozen=True)
class QmlModule:
    """A QML module the plugin ships real .qml source files through, rather than the flat
    qrc prefix — its own directory, closed over its own generated qmldir instead of the
    flat qrc (S1'/U0: the gate was blind to these files entirely)."""

    uri: str
    source_dir: str
    """Directory, relative to the plugin root, holding this module's own .qml files."""


@dataclass(frozen=True)
class QmlAxis:
    enabled: bool
    reason: str | None = None
    source_roots: tuple[str, ...] = ()
    """Directories, relative to the plugin root, whose every .qml file must be shipped."""
    own_module: str | None = None
    """The plugin's own type-registration QML module URI (no .qml files of its own), or
    null when it registers none."""
    modules: tuple[QmlModule, ...] = ()
    """QML modules that ship real .qml source files. Empty for a plugin with none."""
    accepted_triage: tuple[TriageEntry, ...] = ()


@dataclass(frozen=True)
class TestAxis:
    enabled: bool
    reason: str | None = None
    cmake_lists: str | None = None
    count_pattern: str | None = None


@dataclass(frozen=True)
class ForbiddenSymbolsAxis:
    enabled: bool
    reason: str | None = None
    patterns: tuple[str, ...] = ()


@dataclass(frozen=True)
class MissingDependencyControl:
    """Negative control 1: strip a declared SDK dependency, expect the C++ axis to notice."""

    enabled: bool
    reason: str | None = None
    sdk_subpath: str | None = None
    build_target: str | None = None
    expected_pattern: str | None = None


@dataclass(frozen=True)
class Manifest:
    artifact_name: str
    qt_components: tuple[str, ...]
    qml: QmlAxis
    tests: TestAxis
    forbidden_symbols: ForbiddenSymbolsAxis
    missing_dependency_control: MissingDependencyControl


def _require_keys(obj: object, required: Iterable[str], where: str) -> dict[str, object]:
    """Both directions at once: a missing key is an unclaimed axis, an unknown key is a
    claim this tool never reads. Either one means the manifest and the gate disagree about
    what is being checked, which is the failure this whole file exists to prevent."""
    if not isinstance(obj, dict):
        raise ManifestError(f"{where}: expected an object, got {type(obj).__name__}")
    expected = set(required)
    actual = set(obj)
    missing = sorted(expected - actual)
    unknown = sorted(actual - expected)
    if missing:
        raise ManifestError(f"{where}: missing required key(s): {', '.join(missing)}")
    if unknown:
        raise ManifestError(f"{where}: unknown key(s): {', '.join(unknown)}")
    return obj


def _str(obj: dict[str, object], key: str, where: str) -> str:
    value = obj[key]
    if not isinstance(value, str) or not value.strip():
        raise ManifestError(f"{where}.{key}: expected a non-empty string")
    return value


def _str_list(obj: dict[str, object], key: str, where: str) -> tuple[str, ...]:
    value = obj[key]
    if not isinstance(value, list) or not value:
        raise ManifestError(f"{where}.{key}: expected a non-empty array of strings")
    for item in value:
        if not isinstance(item, str) or not item.strip():
            raise ManifestError(f"{where}.{key}: every entry must be a non-empty string")
    return tuple(value)


def _bool(obj: dict[str, object], key: str, where: str) -> bool:
    value = obj[key]
    if not isinstance(value, bool):
        raise ManifestError(f"{where}.{key}: expected a boolean")
    return value


def _enabled(obj: object, where: str) -> bool:
    if not isinstance(obj, dict) or "enabled" not in obj:
        raise ManifestError(f"{where}: expected an object with an 'enabled' key")
    return _bool(obj, "enabled", where)


def _parse_qml_modules(raw: object) -> tuple[QmlModule, ...]:
    if not isinstance(raw, list):
        raise ManifestError("qml.modules: expected an array")
    modules: list[QmlModule] = []
    seen_uris: set[str] = set()
    seen_dirs: set[str] = set()
    for index, item in enumerate(raw):
        where = f"qml.modules[{index}]"
        entry = _require_keys(item, ("uri", "source_dir"), where)
        uri = _str(entry, "uri", where)
        source_dir = _str(entry, "source_dir", where)
        if uri in seen_uris:
            raise ManifestError(f"qml.modules: {uri!r} is declared more than once")
        if source_dir in seen_dirs:
            raise ManifestError(f"qml.modules: {source_dir!r} is declared more than once")
        seen_uris.add(uri)
        seen_dirs.add(source_dir)
        modules.append(QmlModule(uri=uri, source_dir=source_dir))
    return tuple(modules)


def _parse_qml_axis(raw: object) -> QmlAxis:
    if not _enabled(raw, "qml"):
        off = _require_keys(raw, ("enabled", "reason"), "qml")
        return QmlAxis(enabled=False, reason=_str(off, "reason", "qml"))
    obj = _require_keys(
        raw, ("enabled", "source_roots", "own_module", "modules", "accepted_triage"), "qml"
    )
    own_module = obj["own_module"]
    if own_module is not None and (not isinstance(own_module, str) or not own_module.strip()):
        raise ManifestError("qml.own_module: expected a module URI string, or null")
    modules = _parse_qml_modules(obj["modules"])
    if own_module is not None and own_module in {module.uri for module in modules}:
        raise ManifestError(
            f"qml.own_module and qml.modules both declare {own_module!r} — a module is "
            f"either type-registration-only (own_module) or ships its own .qml files "
            f"(modules), never both"
        )
    triage_raw = obj["accepted_triage"]
    if not isinstance(triage_raw, list):
        raise ManifestError("qml.accepted_triage: expected an array")
    triage: list[TriageEntry] = []
    for index, item in enumerate(triage_raw):
        where = f"qml.accepted_triage[{index}]"
        entry = _require_keys(item, ("pattern", "reason"), where)
        pattern = _str(entry, "pattern", where)
        try:
            re.compile(pattern)
        except re.error as exc:
            raise ManifestError(f"{where}.pattern: not a valid regular expression ({exc})") from exc
        triage.append(TriageEntry(pattern=pattern, reason=_str(entry, "reason", where)))
    return QmlAxis(
        enabled=True,
        source_roots=_str_list(obj, "source_roots", "qml"),
        own_module=own_module,
        modules=modules,
        accepted_triage=tuple(triage),
    )


def _parse_test_axis(raw: object) -> TestAxis:
    if not _enabled(raw, "tests"):
        obj = _require_keys(raw, ("enabled", "reason"), "tests")
        return TestAxis(enabled=False, reason=_str(obj, "reason", "tests"))
    obj = _require_keys(raw, ("enabled", "cmake_lists", "count_pattern"), "tests")
    pattern = _str(obj, "count_pattern", "tests")
    try:
        re.compile(pattern)
    except re.error as exc:
        raise ManifestError(f"tests.count_pattern: not a valid regular expression ({exc})") from exc
    return TestAxis(
        enabled=True,
        cmake_lists=_str(obj, "cmake_lists", "tests"),
        count_pattern=pattern,
    )


def _parse_forbidden_symbols(raw: object) -> ForbiddenSymbolsAxis:
    where = "forbidden_symbols"
    if not _enabled(raw, where):
        obj = _require_keys(raw, ("enabled", "reason"), where)
        return ForbiddenSymbolsAxis(enabled=False, reason=_str(obj, "reason", where))
    obj = _require_keys(raw, ("enabled", "patterns", "reason"), where)
    patterns = _str_list(obj, "patterns", where)
    for pattern in patterns:
        try:
            re.compile(pattern)
        except re.error as exc:
            raise ManifestError(f"{where}.patterns: {pattern!r} is not a regex ({exc})") from exc
    return ForbiddenSymbolsAxis(enabled=True, reason=_str(obj, "reason", where), patterns=patterns)


def _parse_missing_dependency_control(raw: object) -> MissingDependencyControl:
    where = "missing_dependency_control"
    if not _enabled(raw, where):
        obj = _require_keys(raw, ("enabled", "reason"), where)
        return MissingDependencyControl(enabled=False, reason=_str(obj, "reason", where))
    obj = _require_keys(raw, ("enabled", "sdk_subpath", "build_target", "expected_pattern"), where)
    pattern = _str(obj, "expected_pattern", where)
    try:
        re.compile(pattern)
    except re.error as exc:
        raise ManifestError(f"{where}.expected_pattern: not a regex ({exc})") from exc
    return MissingDependencyControl(
        enabled=True,
        sdk_subpath=_str(obj, "sdk_subpath", where),
        build_target=_str(obj, "build_target", where),
        expected_pattern=pattern,
    )


def parse_manifest(raw: object) -> Manifest:
    """Validate a decoded plugin-verify.json into a Manifest, or raise ManifestError."""
    if not isinstance(raw, dict):
        raise ManifestError("manifest: expected a JSON object")
    # `$schema` is editor/pre-commit metadata, mirroring .github/build-config.json.
    body = {key: value for key, value in raw.items() if key != "$schema"}
    obj = _require_keys(
        body,
        (
            "artifact_name",
            "qt_components",
            "qml",
            "tests",
            "forbidden_symbols",
            "missing_dependency_control",
        ),
        "manifest",
    )
    return Manifest(
        artifact_name=_str(obj, "artifact_name", "manifest"),
        qt_components=_str_list(obj, "qt_components", "manifest"),
        qml=_parse_qml_axis(obj["qml"]),
        tests=_parse_test_axis(obj["tests"]),
        forbidden_symbols=_parse_forbidden_symbols(obj["forbidden_symbols"]),
        missing_dependency_control=_parse_missing_dependency_control(
            obj["missing_dependency_control"]
        ),
    )


def load_manifest(plugin_root: Path) -> Manifest:
    path = plugin_root / MANIFEST_FILENAME
    if not path.is_file():
        raise ManifestError(
            f"no {MANIFEST_FILENAME} in {plugin_root} — every plugin must declare every "
            f"axis of the gate, including the ones it opts out of"
        )
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise ManifestError(f"{path}: not valid JSON ({exc})") from exc
    return parse_manifest(raw)


# --- The C++ axis: declared vs guaranteed ------------------------------------------------

# Words that may follow COMPONENTS without being one.
_FIND_PACKAGE_KEYWORDS = frozenset(
    {
        "REQUIRED",
        "QUIET",
        "CONFIG",
        "EXACT",
        "MODULE",
        "GLOBAL",
        "NO_MODULE",
        "NO_DEFAULT_PATH",
        "OPTIONAL_COMPONENTS",
    }
)

_FIND_PACKAGE_QT6 = re.compile(
    r"find_package\s*\(\s*Qt6\b(?P<args>[^)]*)\)", re.IGNORECASE | re.DOTALL
)


def strip_cmake_comments(cmake_text: str) -> str:
    """Drop `#`-to-end-of-line before anything else looks at the text.

    Stripping later is not equivalent: the call-matching regex stops at the first `)`, so a
    closing paren inside a comment truncates the component list — and the resulting mismatch
    message names the CMake call as authoritative, inviting an author to "fix" the manifest
    and silently drop a genuinely unguaranteed component. A commented-out `find_package` is
    the same bug pointing the other way.
    """
    return "\n".join(line.split("#", 1)[0] for line in cmake_text.splitlines())


def parse_qt_components(cmake_text: str) -> tuple[str, ...]:
    """The Qt6 components a plugin's CMake actually asks for.

    Raises when there is no such call at all: a plugin that links Qt without declaring it
    would otherwise make this axis resolve to zero work and pass by default.
    """
    components: list[str] = []
    for match in _FIND_PACKAGE_QT6.finditer(strip_cmake_comments(cmake_text)):
        args = match.group("args")
        upper = args.upper()
        index = upper.find("COMPONENTS")
        if index < 0:
            continue
        for word in args[index + len("COMPONENTS") :].split():
            if word.upper() in _FIND_PACKAGE_KEYWORDS:
                break
            if word.startswith("$"):
                continue
            components.append(word)
    if not components:
        raise GateError(
            "no find_package(Qt6 ... COMPONENTS ...) call found in the plugin's CMake — "
            "nothing to diff against the SDK's guaranteed component set"
        )
    seen: dict[str, None] = {}
    for component in components:
        seen.setdefault(component, None)
    return tuple(seen)


def find_cmake_lists(plugin_root: Path) -> list[Path]:
    """Every CMakeLists.txt in the plugin, not just the top-level one.

    A `find_package(Qt6 ... COMPONENTS ...)` in a subdirectory is exactly as capable of
    depending on an unguaranteed Qt module as one in the root, and it resolves against the
    developer's own full Qt just as happily — so a root-only scan leaves the axis blind
    one directory down.
    """
    found: list[Path] = []
    base = plugin_root.resolve()
    for dirpath, dirnames, filenames in os.walk(base):
        _prune_top_level(base, dirpath, dirnames)
        if "CMakeLists.txt" in filenames:
            found.append(Path(dirpath) / "CMakeLists.txt")
    if not found:
        raise GateError(f"no CMakeLists.txt anywhere under {plugin_root}")
    return sorted(found)


def check_qt_components(declared: Sequence[str], cmake_text: str) -> None:
    """Two checks on one axis, both of which must hold.

    The manifest's list must match what the plugin's CMake asks for (otherwise the manifest
    is decoration that drifts), and every component must be one the SDK guarantees
    (otherwise the plugin depends on a Qt module a leaner install won't have — the failure
    that motivated this whole axis).
    """
    duplicates = sorted({name for name in declared if list(declared).count(name) > 1})
    if duplicates:
        raise ManifestError(
            f"qt_components lists {', '.join(duplicates)} more than once — the set comparison "
            f"below would hide it"
        )
    actual = parse_qt_components(cmake_text)
    if set(declared) != set(actual):
        raise GateError(
            f"qt_components in the manifest {sorted(declared)} does not match the "
            f"find_package(Qt6 ... COMPONENTS ...) call {sorted(actual)} — one of the two "
            f"is wrong, and the manifest is what the guaranteed-set check reads"
        )
    unguaranteed = sorted(set(declared) - GUARANTEED_QT_COMPONENTS)
    if unguaranteed:
        raise GateError(
            f"the plugin requires Qt6 component(s) the SDK does not guarantee: "
            f"{', '.join(unguaranteed)}. They may resolve against this machine's Qt and "
            f"still be absent where the host is built."
        )


# --- The test axis -----------------------------------------------------------------------


def expected_test_count(cmake_text: str, pattern: str) -> int:
    """How many tests the plugin's own CMake registers.

    Derived rather than hardcoded so adding a test cannot leave the check behind. Zero is
    an error, not an answer: a count of zero would make the comparison below vacuous, which
    is how a suite that never configured reads as a clean pass.
    """
    count = len(re.findall(pattern, cmake_text, re.MULTILINE))
    if count == 0:
        raise GateError(
            f"the test-count pattern /{pattern}/ matched nothing — the expected-count "
            f"check has nothing to compare against, so it would pass on an empty suite"
        )
    return count


def parse_ctest_total(output: str) -> int:
    """The count `ctest -N` reports.

    `ctest` prints "No tests were found!!!" and exits 0, so a missing enable_testing() — or
    a test/ subdirectory that silently didn't configure — reads as a clean pass to anything
    that only looks at the exit code. A missing "Total Tests:" line is likewise an error
    here, never a zero: silence must not be able to look like a measurement.
    """
    match = re.search(r"^Total Tests:\s*(\d+)\s*$", output, re.MULTILINE)
    if match is None:
        raise GateError(
            "ctest -N printed no 'Total Tests:' line — the suite count could not be read, "
            "which is not the same as a count of zero"
        )
    return int(match.group(1))


# --- The forbidden-symbol axis ------------------------------------------------------------


def find_forbidden_symbols(nm_output: str, patterns: Sequence[str]) -> list[str]:
    """Undefined symbols the plugin must not have. Matched case-insensitively."""
    hits: list[str] = []
    compiled = [re.compile(pattern, re.IGNORECASE) for pattern in patterns]
    for line in nm_output.splitlines():
        if any(expression.search(line) for expression in compiled):
            hits.append(line.strip())
    return hits


def check_forbidden_symbols(
    artifact: Path, patterns: Sequence[str], nm_runner: Callable[[Path], tuple[int, str]]
) -> None:
    """Verify the instrument, three ways, before believing a clean result.

    `nm -u <missing file> | grep …` reports "no undefined symbols" just as cheerfully when
    nm found no file to read — so the artifact must exist, nm must have succeeded, and it
    must have printed something. All three matter: nm exits 1 with a diagnostic on a file it
    cannot parse, and that diagnostic matches no forbidden pattern, so a binary nm could not
    read is otherwise indistinguishable from a clean one. A linked shared library always has
    undefined symbols, so an empty listing is broken instrumentation, not cleanliness.
    """
    if not artifact.is_file():
        raise GateError(
            f"no standalone artifact at {artifact} — there is nothing to check for "
            f"forbidden symbols, and an absent file must not read as a clean one"
        )
    returncode, output = nm_runner(artifact)
    if returncode != 0:
        raise GateError(
            f"nm could not read {artifact} (exit {returncode}) — its symbols were never "
            f"inspected, which is not the same as finding none.\n{output}"
        )
    if not output.strip():
        raise GateError(
            f"nm listed no undefined symbols at all in {artifact} — a linked shared library "
            f"always has some, so this is a broken measurement rather than a clean result"
        )
    hits = find_forbidden_symbols(output, patterns)
    if hits:
        raise GateError(
            "forbidden undefined symbol(s) in the standalone artifact:\n  " + "\n  ".join(hits)
        )


# --- The build-marker axis ----------------------------------------------------------------
#
# The host reports which build of a plugin is executing by resolving this symbol in the
# MAPPED IMAGE (QGCPluginLoader::readBuildMarker). Everything it could read from the file
# instead — manifest version, size, mtime, hash — names the build that was deployed, which
# is precisely the case the marker exists to distinguish. The generator ships inside the
# SDK (lib/cmake/QGCPluginAPI/QGCPluginBuildMarker.cmake), so a standalone plugin that
# never calls qgc_plugin_build_marker() silently reports nothing — visible nowhere except
# here, since the in-tree dev loop gets the marker from qgc_add_plugin() regardless.
#
# Not a manifest axis: unlike Qt components or QML roots, this is one SDK-wide invariant
# with nothing per-plugin to declare.

BUILD_MARKER_SYMBOL = "qgcPluginBuildMarker"

_BUILD_MARKER_VALUE = re.compile(r'return\s+"([^"]*)"\s*;')


def parse_build_marker_source(text: str) -> str:
    """The marker value the generated translation unit returns."""
    match = _BUILD_MARKER_VALUE.search(text)
    if match is None:
        raise GateError(
            "the generated build-marker source returns no string literal — the generator "
            "wrote something this gate cannot read, so the value in the binary is unknown"
        )
    value = match.group(1)
    if not value.strip():
        raise GateError(
            "the generated build-marker source returns an empty string — an empty marker is "
            "indistinguishable from a plugin that carries no marker at all"
        )
    return value


def find_build_marker_source(build_dir: Path) -> Path:
    """The one generated marker TU in the standalone build tree.

    Absence is the failure this axis exists for: it means the plugin's standalone
    CMakeLists.txt never called the SDK's generator, and the released plugin — the
    out-of-tree one — reports no build at all while the in-tree dev loop looks fine.
    """
    found = sorted(build_dir.rglob("*_BuildMarker.cc"))
    if not found:
        # Two different mistakes land here and they point at opposite fixes. The generator
        # script is written at configure time by the call itself, so its presence says the
        # call was made and only the returned source was never added to a target — CMake
        # then emits no build statement for the custom command at all, and the .cc never
        # appears. Reporting "you never called it" in that case sends the author looking
        # for a line they already wrote.
        orphan_scripts = sorted(build_dir.rglob("*_GenerateBuildMarker.cmake"))
        if orphan_scripts:
            raise GateError(
                "the standalone build generated a build-marker generator but no marker "
                "source:\n  " + "\n  ".join(str(path) for path in orphan_scripts) + "\n"
                "qgc_plugin_build_marker() was called, but the source it returns in "
                "OUT_SOURCE was never added to the plugin target, so the command never runs."
            )
        raise GateError(
            f"the standalone build generated no *_BuildMarker.cc under {build_dir} — the "
            f"plugin's CMakeLists.txt never called qgc_plugin_build_marker(), so the host "
            f"cannot tell which build of it is running"
        )
    if len(found) > 1:
        raise GateError(
            "the standalone build generated more than one build-marker source:\n  "
            + "\n  ".join(str(path) for path in found)
            + "\nWhich one ends up in the artifact is not something this gate can tell."
        )
    return found[0]


def build_marker_script_for(source: Path) -> Path:
    """The generator script beside a marker TU — a declared dependency of it."""
    script = source.with_name(source.name.replace("_BuildMarker.cc", "_GenerateBuildMarker.cmake"))
    if not script.is_file():
        raise GateError(
            f"no marker generator script at {script} — the regeneration check has nothing "
            f"whose change should produce a new marker"
        )
    return script


def check_marker_symbol_exported(
    artifact: Path,
    nm_runner: Callable[[Path], tuple[int, str]],
    *,
    exact_names: bool = False,
    tool: str = "nm",
) -> None:
    """The symbol must be *exported*, not merely present in the source.

    Same instrument discipline as the forbidden-symbol axis, for the same reason: nm
    failing to read a file, or listing nothing at all, must not be able to look like an
    answer. Here the direction is inverted — a broken measurement would report the symbol
    missing, and "missing" is exactly what this check treats as a failure — so the
    instrument checks come first and say so distinctly.

    `tool` names the reader in the messages. `exact_names` is for a lister that prints one
    bare export name per line (the dumpbin reader). The host resolves the marker by its plain
    C name, so a C++-mangled export that merely contains the name must not pass.
    """
    if not artifact.is_file():
        raise GateError(f"no standalone artifact at {artifact} to read the build marker from")
    returncode, output = nm_runner(artifact)
    if returncode != 0:
        raise GateError(
            f"{tool} could not read {artifact} (exit {returncode}) — its symbols were never "
            f"inspected, which is not the same as finding no marker.\n{output}"
        )
    if not output.strip():
        raise GateError(
            f"{tool} listed no defined symbols at all in {artifact} — a linked plugin always has "
            f"some, so this is broken instrumentation rather than a missing marker"
        )
    # Mach-O prefixes C symbols with an underscore; ELF does not.
    if exact_names:
        found = any(
            line.strip() in {BUILD_MARKER_SYMBOL, f"_{BUILD_MARKER_SYMBOL}"}
            for line in output.splitlines()
        )
    else:
        found = re.search(rf"\b_?{BUILD_MARKER_SYMBOL}\b", output) is not None
    if not found:
        raise GateError(
            f"the standalone artifact exports no {BUILD_MARKER_SYMBOL} — the host would read "
            f"an empty build marker for a plugin built the way real plugins ship"
        )


def check_marker_embedded(artifact: Path, marker: str, label: str) -> None:
    """The value the generator wrote must be inside the binary that shipped.

    A marker regenerated but never linked is the whole in-place-upgrade failure in
    miniature: the value on disk is new, the value executing is old.
    """
    if not artifact.is_file():
        raise GateError(f"no standalone artifact at {artifact} to search for the build marker")
    if marker.encode("utf-8") not in artifact.read_bytes():
        raise GateError(
            f"{label}: the artifact does not contain the marker {marker!r} the build just "
            f"generated — the regenerated marker never reached the linked binary"
        )


def check_marker_not_embedded(artifact: Path, marker: str, label: str) -> None:
    if not artifact.is_file():
        raise GateError(f"no standalone artifact at {artifact} to search for the build marker")
    if marker.encode("utf-8") in artifact.read_bytes():
        raise GateError(
            f"{label}: the artifact still contains the previous marker {marker!r} — it was "
            f"not relinked, so its marker names a build other than the one on disk"
        )


# --- Windows exports: dumpbin ---------------------------------------------------------------
#
# Windows has no nm. `dumpbin /exports` comes with the MSVC toolchain and prints the export
# table as text. A listing is only believed once it parses completely: the header must be
# there, the table must be there, and the number of names it declares must equal the number
# of rows read. A tool that printed an error, or a format this parser does not know, then
# fails the gate instead of reading as a binary with no marker or, worse, a clean one.

_DUMPBIN_EXPORTS_HEADER = "Section contains the following exports for"
_DUMPBIN_TABLE_HEADER = re.compile(r"^\s*ordinal\s+hint\s+RVA\s+name\s*$")
_DUMPBIN_NAME_COUNT = re.compile(r"^\s*(\d+)\s+number of names\s*$")
# `ordinal hint RVA name [= forwarded-or-undecorated text]`. The hint is hex and a forwarded
# export has no RVA column. An export by ordinal only has no name and is not matched.
_DUMPBIN_EXPORT_ROW = re.compile(
    r"^\s*(\d+)\s+[0-9A-Fa-f]+\s+(?:[0-9A-Fa-f]{8}\s+)?(?P<name>[^\s=]+)(?:\s+=\s+.*)?$"
)


def parse_dumpbin_exports(text: str) -> list[str]:
    """The exported names from `dumpbin /exports` output; an unparseable table is an error."""
    lines = text.splitlines()
    if not any(_DUMPBIN_EXPORTS_HEADER in line for line in lines):
        raise GateError(
            f"dumpbin printed no export table (no '{_DUMPBIN_EXPORTS_HEADER}' line) — the "
            f"binary exports nothing or the output is not what this gate reads, and neither "
            f"may stand in for a marker that was found.\n{text}"
        )
    declared: int | None = None
    table_start: int | None = None
    for index, line in enumerate(lines):
        count = _DUMPBIN_NAME_COUNT.match(line)
        if count is not None:
            declared = int(count.group(1))
        if _DUMPBIN_TABLE_HEADER.match(line):
            table_start = index + 1
            break
    if declared is None or table_start is None:
        raise GateError(
            "dumpbin printed an export section this gate cannot read (no 'number of names' "
            f"count or no 'ordinal hint RVA name' table header).\n{text}"
        )
    names: list[str] = []
    for line in lines[table_start:]:
        if not line.strip():
            if names:
                break
            continue
        row = _DUMPBIN_EXPORT_ROW.match(line)
        if row is None:
            break
        if row.group("name") != "[NONAME]":
            names.append(row.group("name"))
    if len(names) != declared:
        raise GateError(
            f"dumpbin declares {declared} exported name(s) but {len(names)} were read from "
            f"its table — a partial read is not a measurement.\n{text}"
        )
    return names


def require_dumpbin(which: Callable[[str], str | None] = shutil.which) -> str:
    """The dumpbin executable, or an error naming the shell it needs.

    Looked up once, before anything builds: a gate that only discovers at the marker axis
    that it cannot read exports has spent a full build to learn nothing.
    """
    found = which("dumpbin")
    if found is None:
        raise GateError(
            "dumpbin is not on PATH, so the build-marker axis cannot read the plugin's "
            "exports. Run the gate from a shell with the MSVC toolchain on PATH (a "
            "`vcvars64` shell); there is no fallback, because an unread export table is not "
            "a pass."
        )
    return found


def dumpbin_export_lister(
    capture: Callable[..., tuple[int, str]], dumpbin: str
) -> Callable[[Path], tuple[int, str]]:
    """An nm-shaped runner over dumpbin: (exit code, one bare export name per line)."""

    def lister(path: Path) -> tuple[int, str]:
        returncode, output = capture(dumpbin, "/exports", str(path))
        if returncode != 0:
            return returncode, output
        return 0, "\n".join(parse_dumpbin_exports(output))

    return lister


# --- The QML axis --------------------------------------------------------------------------


@dataclass(frozen=True)
class QrcEntry:
    prefix: str
    alias: str | None
    path: str


def parse_qrc(text: str) -> list[QrcEntry]:
    """Every <file> entry in a .qrc, aliased or not.

    Unaliased entries are kept rather than skipped: such an entry still ships the file, just
    to a different resource path than every sibling resolves through — broken at runtime and
    invisible to a scan that only looks for `alias=`.
    """
    try:
        root = ElementTree.fromstring(text)
    except ElementTree.ParseError as exc:
        raise GateError(f"the plugin's .qrc is not valid XML ({exc})") from exc
    entries: list[QrcEntry] = []
    for resource in root.iter("qresource"):
        prefix = resource.get("prefix", "")
        for file_element in resource.iter("file"):
            path = (file_element.text or "").strip()
            if not path:
                raise GateError("the plugin's .qrc has a <file> entry with no path")
            entries.append(QrcEntry(prefix=prefix, alias=file_element.get("alias"), path=path))
    return entries


def flatten_qml_entries(entries: Sequence[QrcEntry]) -> dict[str, str]:
    """alias -> source path, for the .qml entries of the flat /qml prefix.

    The resource tree aliases every .qml flat into one prefix, so a file in qml/views/
    resolves a sibling in qml/components/ by plain same-directory lookup at runtime.
    Reconstructing that layout is what makes qmllint see the shape that actually ships
    instead of the source directory tree.
    """
    flat: dict[str, str] = {}
    unaliased: list[str] = []
    misprefixed: list[str] = []
    for entry in entries:
        if not entry.path.endswith(".qml"):
            continue
        if "/" + entry.prefix.strip("/") != QML_RESOURCE_PREFIX:
            # Not skipped: a .qml under some other prefix still ships, just where no sibling
            # resolves it — the same breakage as an unaliased entry, and just as invisible
            # to a scan that only looks at the prefix it expected to find.
            misprefixed.append(f"{entry.path} (under prefix {entry.prefix!r})")
            continue
        if entry.alias is None:
            unaliased.append(entry.path)
            continue
        existing = flat.get(entry.alias)
        if existing is not None:
            raise GateError(
                f"the .qrc aliases two different files to {entry.alias!r} "
                f"({existing} and {entry.path}) — the flat prefix cannot hold both, so one "
                f"of them would never ship"
            )
        flat[entry.alias] = entry.path
    if misprefixed:
        raise GateError(
            f"QML entries in the .qrc outside the {QML_RESOURCE_PREFIX!r} prefix:\n  "
            + "\n  ".join(sorted(misprefixed))
        )
    if unaliased:
        raise GateError(
            "QML entries in the .qrc with no alias=:\n  "
            + "\n  ".join(sorted(unaliased))
            + "\nEvery .qml must be aliased flat into the QML prefix — sibling components "
            "resolve by same-directory lookup at runtime, and an unaliased file lands "
            "somewhere else."
        )
    return flat


def find_qml_sources(plugin_root: Path, source_roots: Sequence[str]) -> list[str]:
    """Every .qml under the declared source roots, as plugin-root-relative POSIX paths.

    The plugin's own build tree is skipped — this tool creates one inside the scratch copy
    it is inspecting, and a generated .qml in there is not something the plugin ships.
    """
    found: list[str] = []
    # Resolved on both sides: the scratch tree lives under a temp dir that is itself a
    # symlink on macOS (/var -> /private/var), so an unresolved base makes every path look
    # like it is outside the plugin.
    base = plugin_root.resolve()
    for root_name in source_roots:
        root = (base / root_name).resolve()
        if not root.is_dir():
            raise GateError(f"qml.source_roots names {root_name!r}, which is not a directory")
        for dirpath, dirnames, filenames in os.walk(root):
            _prune_top_level(base, dirpath, dirnames)
            for filename in filenames:
                if filename.endswith(".qml"):
                    relative = Path(dirpath, filename).relative_to(base)
                    found.append(relative.as_posix())
    return sorted(set(found))


def check_qrc_closure(shipped: Iterable[str], sources: Sequence[str], plugin_root: Path) -> None:
    """Close the .qrc over the source tree both ways.

    A .qml that isn't in the .qrc doesn't ship, and fails at runtime on the one page that
    loads it; a .qrc entry with no file is a build that cannot find a file whose absence is
    otherwise inert.
    """
    shipped_set = set(shipped)
    missing = sorted(path for path in shipped_set if not (plugin_root / path).is_file())
    if missing:
        raise GateError(
            "the .qrc references QML files that do not exist:\n  " + "\n  ".join(missing)
        )
    unshipped = sorted(set(sources) - shipped_set)
    if unshipped:
        raise GateError(
            "QML files under the declared source roots that the .qrc does not ship:\n  "
            + "\n  ".join(unshipped)
            + "\nAdd them to the .qrc or delete them."
        )
    if not shipped_set:
        # Positive control on the gate's own input. Everything above reports what is WRONG;
        # nothing so far would notice the set being EMPTY — and qmllint with no files prints
        # usage, emits no diagnostics, and exits 0. Same shape as the ctest trap above.
        raise GateError(
            "the .qrc ships no QML at all — qmllint over an empty file list reports nothing "
            "and exits 0, so this would read as a clean lint"
        )


def exclude_module_sources(sources: Sequence[str], modules: Sequence[QmlModule]) -> list[str]:
    """Drop files that belong to a declared QML module from a source list before the flat
    qrc is closed over it — such a file ships through its own module, never the flat prefix,
    so the flat closure must not demand it."""
    module_dirs = [Path(module.source_dir) for module in modules]
    kept: list[str] = []
    for source in sources:
        path = Path(source)
        if any(path == directory or directory in path.parents for directory in module_dirs):
            continue
        kept.append(source)
    return kept


def parse_qmldir_module_files(text: str) -> set[str]:
    """The .qml files a generated qmldir actually declares as part of the module — every
    qt_add_qml_module()-authored `<Type> <version> <file>` / `singleton ...` line, keyed by
    the last whitespace-separated token. Directive lines (module/typeinfo/prefer/depends/
    import/classname/plugin/...) never end in .qml, so this needs no allowlist of line shapes.
    """
    files: set[str] = set()
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        token = line.rsplit(maxsplit=1)[-1]
        if token.endswith(".qml"):
            files.add(token)
    return files


def check_module_closure(
    uri: str, source_dir: str, sources: Sequence[str], qmldir_text: str
) -> None:
    """Close a QML module's own generated qmldir over the .qml files that actually sit in
    its source directory — the module-scoped mirror of check_qrc_closure.

    Before this, a file living under a module's source directory was invisible everywhere:
    excluded from the flat qrc closure (it ships through the module, not the flat prefix)
    and never checked against the module's own QML_FILES either — S1's measured blindness.
    A file present on disk but absent from what the module actually generates is not shipped
    through it and resolves nowhere.
    """
    base = Path(source_dir)
    on_disk = {Path(source).relative_to(base).as_posix() for source in sources}
    declared = parse_qmldir_module_files(qmldir_text)
    undeclared = sorted(on_disk - declared)
    if undeclared:
        raise GateError(
            f"{uri}: .qml file(s) under {source_dir} that its own generated qmldir does not "
            f"list as part of the module — present on disk but shipped nowhere:\n  "
            + "\n  ".join(undeclared)
            + "\nAdd them to the module's QML_FILES or delete them."
        )
    missing = sorted(declared - on_disk)
    if missing:
        raise GateError(
            f"{uri}: the generated qmldir lists .qml file(s) that do not exist under "
            f"{source_dir}:\n  " + "\n  ".join(missing)
        )


def inject_import(qml_text: str, import_statement: str) -> str:
    """Insert an import into the import block, for negative control 3.

    Appending it after the root object would not be parsed as an import at all, and qmllint
    would say nothing about it — a control that always "passes" while testing nothing. This
    repo has been bitten by exactly that twice, so the absence of an import block is an
    error rather than a fallback to appending.
    """
    lines = qml_text.splitlines()
    for index, line in enumerate(lines):
        if line.startswith("import "):
            lines.insert(index + 1, f"import {import_statement}")
            return "\n".join(lines) + "\n"
    raise GateError(
        "the file chosen for the base-module reach control has no import statement, so an "
        "injected import could not land inside the import block — the control would test "
        "nothing"
    )


def qmllint_error_lines(output: str) -> list[str]:
    """The diagnostics triage reasons about. Deliberately narrow — see below for what it
    cannot see."""
    return [line for line in output.splitlines() if line.startswith("Error: ")]


def qmllint_syntax_lines(output: str) -> list[str]:
    """Diagnostics about a file qmllint could not parse, at whatever severity.

    qmllint reports these as `Warning: ... [syntax]` and exits non-zero; there is no
    severity flag that promotes them, so they never appear as `Error:` lines and triage
    never sees them. They are checked separately, and are never triageable: a file that
    cannot be parsed is not a file whose diagnostics anyone can reason about.

    An exit code alone cannot stand in for this. Triaged errors legitimately leave the exit
    code non-zero, so for any plugin with an accepted-triage entry — and such an entry must
    match something every run or the gate fails — a non-zero exit is the normal state, and
    a guard keyed on it would be permanently disarmed for exactly the plugins that have the
    most QML.
    """
    return [line for line in output.splitlines() if "[syntax]" in line]


def triage_qmllint_output(
    output: str, accepted: Sequence[TriageEntry]
) -> tuple[list[str], list[TriageEntry]]:
    """Split qmllint's errors into (unaccepted, triage entries that matched nothing).

    An entry that matches nothing is reported so the caller can fail on it: an accepted-
    triage list that only ever grows is how a stale exception ends up silently swallowing
    real diagnostics.
    """
    compiled = [(entry, re.compile(entry.pattern)) for entry in accepted]
    matched: set[str] = set()
    unaccepted: list[str] = []
    for line in qmllint_error_lines(output):
        for entry, expression in compiled:
            if expression.search(line):
                matched.add(entry.pattern)
                break
        else:
            unaccepted.append(line)
    unused = [entry for entry in accepted if entry.pattern not in matched]
    return unaccepted, unused


def assert_control_failed(label: str, returncode: int, output: str, pattern: str) -> None:
    """A negative control must fail, and fail for the reason it is named for.

    A non-zero exit on its own is not evidence — a typo in a fixture path, a missing Qt
    module, any unrelated breakage produces one too, and the control would then "pass"
    while proving nothing about the axis it claims to test.
    """
    if returncode == 0:
        raise GateError(f"{label} passed (exit 0) — the gate is decorative.\n{output}")
    if re.search(pattern, output, re.MULTILINE) is None:
        raise GateError(
            f"{label} failed, but not for the expected reason (no match for /{pattern}/) — "
            f"the control is not testing what it claims.\n{output}"
        )


# --- Platform ------------------------------------------------------------------------------


# The configuration every gate build uses. The SDK ships a Release QGCPluginAPI, and on
# Windows a plugin must link the Release Qt and CRT (a Debug plugin loads a second Qt beside
# the host's). Single-config generators ignore the --config flags this feeds.
BUILD_CONFIG = "Release"


def is_windows() -> bool:
    return os.name == "nt"


def artifact_filename(name: str) -> str:
    if sys.platform == "darwin":
        return f"lib{name}.dylib"
    if is_windows():
        return f"{name}.dll"
    return f"lib{name}.so"


def find_built_artifact(build_dir: Path, name: str, config: str = BUILD_CONFIG) -> Path:
    """The one built artifact, from a single-config or a multi-config build dir.

    A multi-config generator puts it in a per-configuration subfolder. Finding it in both
    places is an error, not a choice: the gate cannot tell which one the build just made.
    """
    filename = artifact_filename(name)
    searched = [build_dir / filename, build_dir / config / filename]
    found = [path for path in searched if path.is_file()]
    if not found:
        raise GateError(
            "the standalone build produced no artifact; looked in:\n  "
            + "\n  ".join(str(path) for path in searched)
        )
    if len(found) > 1:
        raise GateError(
            "the standalone build dir holds the artifact in more than one place:\n  "
            + "\n  ".join(str(path) for path in found)
        )
    return found[0]


def host_plugin_dir(app_name: str, org_name: str, stable_build: bool) -> Path:
    """Where the host loads plugins from — mirrors cmake/modules/PluginHelpers.cmake."""
    directory = app_name if stable_build else f"{app_name} Daily"
    if sys.platform == "darwin":
        base = Path.home() / "Library" / "Application Support"
    elif is_windows():
        base = Path(os.environ.get("APPDATA", str(Path.home())))
    else:
        base = Path.home() / ".local" / "share"
    return base / org_name / directory / "plugins"


# --- Android cross-build ------------------------------------------------------------------------

# The PT_LOAD alignment Android 16 KB-page devices need. The packer's loader check does not
# read segments, so this axis does.
ANDROID_PAGE_ALIGNMENT = 16384

# The Qt kit name and the CMake ABI for each android-* key's arch.
_ANDROID_KITS = {"arm64": ("android_arm64_v8a", "arm64-v8a")}

ANDROID_TESTS_NA_REASON = (
    "the plugin's tests are Android binaries and this host cannot run them; the plugin's tests "
    "run on the desktop legs"
)

_PT_LOAD = 1
_MAX_PROGRAM_HEADERS = 4096


def read_sdk_platform_key(sdk_prefix: Path) -> str | None:
    """The platform key the SDK records, or None when the config records none.

    None means no config, or a config with no key (a pre-key SDK); both keep the desktop path.
    A config that exists but cannot be read raises GateError. An android-* key is what turns
    the cross-build on.
    """
    matches = list(sdk_prefix.glob("lib/cmake/QGCPluginAPI/QGCPluginAPIConfig.cmake"))
    if not matches:
        return None
    try:
        text = matches[0].read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        raise GateError(f"cannot read {matches[0]}: {exc}") from exc
    found = re.search(r'^set\(QGCPluginAPI_PLATFORM_KEY\s+"([^"]*)"\)', text, re.MULTILINE)
    return found.group(1) if found and found.group(1) else None


def is_android_key(key: str | None) -> bool:
    return key is not None and key.startswith("android-")


def android_kit_for_key(key: str) -> tuple[str, str]:
    """(Qt kit directory name, CMake ABI) for an android-* key."""
    arch = key.partition("-")[2]
    if arch not in _ANDROID_KITS:
        raise GateError(
            f"the SDK's platform key '{key}' has no Android kit this gate knows "
            f"(known: {', '.join('android-' + known for known in _ANDROID_KITS)})"
        )
    return _ANDROID_KITS[arch]


def resolve_android_qt_root(qt_root: Path, key: str) -> Path:
    """The Android kit named by --qt-root, checked against the SDK's key.

    A desktop kit here would configure a desktop build against an Android SDK, and the failure
    would show up far from its cause.
    """
    kit, _ = android_kit_for_key(key)
    if qt_root.name != kit:
        raise GateError(
            f"the SDK's platform key is '{key}', which needs the Qt kit '{kit}', but --qt-root "
            f"(or QT_ROOT) names {qt_root}; pass the Android kit's prefix as --qt-root"
        )
    return qt_root


def resolve_host_qt_root(explicit: str | None, android_qt_root: Path) -> Path:
    """The desktop kit that supplies qmllint and QT_HOST_PATH, at the Android kit's version.

    Without --host-qt-root, the desktop kit beside the Android one is used. Nothing found is an
    error: a cross-build without the host kit has no moc, rcc or qmllint.
    """
    if explicit:
        host = Path(explicit).expanduser()
    else:
        siblings = [path for path in android_qt_root.parent.iterdir() if path.is_dir()]
        desktop = [
            path for path in siblings if is_desktop_kit(path.name, sys.platform, platform.machine())
        ]
        if not desktop:
            raise GateError(
                f"no host Qt kit beside the Android kit {android_qt_root}; pass --host-qt-root"
            )
        if len(desktop) > 1:
            raise GateError(
                f"more than one desktop Qt kit beside the Android kit {android_qt_root}; pass "
                f"--host-qt-root to choose:\n  "
                + "\n  ".join(str(path) for path in sorted(desktop))
            )
        host = desktop[0]
    if not (host / "lib" / "cmake" / "Qt6").is_dir():
        raise GateError(f"{host} is not a host Qt prefix (no lib/cmake/Qt6); pass --host-qt-root")
    if not is_desktop_kit(host.name, sys.platform, platform.machine()):
        raise GateError(f"--host-qt-root {host} is not a desktop kit for this host")
    if host.parent.name != android_qt_root.parent.name:
        raise GateError(
            f"the host Qt {host.parent.name} and the Android Qt {android_qt_root.parent.name} "
            f"differ; the cross-build needs the same version"
        )
    return host


def find_ndk_llvm_nm(env: dict[str, str] | None = None) -> Path:
    """The NDK's llvm-nm, from ANDROID_NDK_ROOT. A missing NDK or tool is an error.

    The system nm reads an ELF file, but it is not the NDK's tool, and a host without one
    (macOS) would pass the symbol axes by reading nothing.
    """
    root = (env if env is not None else os.environ).get("ANDROID_NDK_ROOT")
    if not root:
        raise GateError(
            "an Android SDK needs the NDK that built it: set ANDROID_NDK_ROOT to the NDK folder"
        )
    ndk = Path(root).expanduser()
    if not ndk.is_dir():
        raise GateError(f"ANDROID_NDK_ROOT is {ndk}, which is not a directory")
    found = sorted(ndk.glob("toolchains/llvm/prebuilt/*/bin/llvm-nm"))
    if not found:
        raise GateError(f"no llvm-nm under {ndk}/toolchains/llvm/prebuilt/*/bin")
    if not os.access(found[0], os.X_OK):
        raise GateError(f"{found[0]} is not executable")
    return found[0]


def read_load_alignments(path: Path) -> list[int] | None:
    """p_align of every PT_LOAD segment, or None when the file is not a readable ELF file.

    Bounds-checked like pack_plugin.read_elf_info: a truncated or hostile header yields None,
    never an exception and never an empty list that reads as "no segments to misalign".
    """
    try:
        with path.open("rb") as handle:
            size = os.fstat(handle.fileno()).st_size
            ident = handle.read(16)
            if len(ident) < 16 or ident[:4] != b"\x7fELF" or ident[4] not in (1, 2):
                return None
            if ident[5] not in (1, 2):
                return None
            is_64 = ident[4] == 2
            order = "little" if ident[5] == 1 else "big"

            def uint(offset: int, width: int) -> int | None:
                if offset < 0 or offset + width > size:
                    return None
                handle.seek(offset)
                raw = handle.read(width)
                return int.from_bytes(raw, order) if len(raw) == width else None

            if is_64:
                phoff, phentsize, phnum = uint(32, 8), uint(54, 2), uint(56, 2)
                align_at, align_width, min_entry = 48, 8, 56
            else:
                phoff, phentsize, phnum = uint(28, 4), uint(42, 2), uint(44, 2)
                align_at, align_width, min_entry = 28, 4, 32
            if phoff is None or phentsize is None or phnum is None:
                return None
            if phnum == 0 or phnum > _MAX_PROGRAM_HEADERS or phentsize < min_entry:
                return None
            alignments: list[int] = []
            for index in range(phnum):
                base = phoff + index * phentsize
                kind = uint(base, 4)
                align = uint(base + align_at, align_width)
                if kind is None or align is None:
                    return None
                if kind == _PT_LOAD:
                    alignments.append(align)
            return alignments
    except (OSError, ValueError, OverflowError):
        return None


def check_android_elf(artifact: Path, key: str) -> list[int]:
    """The built library is what `key` promises: machine, Android mark, 16 KB PT_LOAD pages.

    The machine and the mark come from pack_plugin.check_binary_matches_key, the same check the
    packer runs, so a library this passes is one the packer accepts. Returns the alignments.
    """
    if not artifact.is_file():
        raise GateError(f"no standalone artifact at {artifact} to read as an ELF file")
    try:
        pack_plugin.check_binary_matches_key(artifact, key)
    except pack_plugin.PackError as exc:
        raise GateError(f"ELF axis: {exc}") from exc
    alignments = read_load_alignments(artifact)
    if not alignments:
        raise GateError(
            f"ELF axis: {artifact.name} has no readable PT_LOAD segments, so its page "
            f"alignment was never measured"
        )
    short = [align for align in alignments if align < ANDROID_PAGE_ALIGNMENT]
    if short:
        listed = ", ".join(hex(align) for align in short)
        raise GateError(
            f"ELF axis: {artifact.name} has PT_LOAD alignment {listed}, below "
            f"{hex(ANDROID_PAGE_ALIGNMENT)} (16 KB). A device with 16 KB pages cannot map it"
        )
    return alignments


# --- Process plumbing -----------------------------------------------------------------------


@dataclass
class Runner:
    """Runs commands, echoing what it runs. Captured output is returned, never swallowed."""

    env: dict[str, str] | None = None
    verbose: bool = True

    def capture(self, *args: str | Path, cwd: Path | None = None) -> tuple[int, str]:
        command = [str(arg) for arg in args]
        if self.verbose:
            print(f"  $ {' '.join(command)}", flush=True)
        try:
            result = subprocess.run(
                command, cwd=cwd, capture_output=True, text=True, check=False, env=self.env
            )
        except OSError as exc:
            # A tool that is not installed must stop the gate with its name, not escape as a
            # traceback and not read as an empty result.
            raise GateError(f"could not run {command[0]}: {exc}") from exc
        return result.returncode, result.stdout + result.stderr

    def check(self, label: str, *args: str | Path, cwd: Path | None = None) -> str:
        returncode, output = self.capture(*args, cwd=cwd)
        if returncode != 0:
            raise GateError(f"{label} (exit {returncode})\n{output}")
        return output


def step(message: str) -> None:
    print(f"\n=== {message} ===", flush=True)


# --- Environment resolution --------------------------------------------------------------------


def version_key(name: str) -> tuple[int, ...]:
    """Numeric ordering for a dotted version directory name, falling back to zeros."""
    parts: list[int] = []
    for chunk in name.split("."):
        parts.append(int(chunk) if chunk.isdigit() else 0)
    return tuple(parts)


def is_desktop_kit(kit: str, system: str, machine: str) -> bool:
    """Whether a Qt kit directory name is a desktop kit for this host.

    A Qt install holds one directory per kit under its version (`gcc_64`, `macos`,
    `android_arm64_v8a`, `wasm_singlethread`, `ios`, ...). Only the host's own desktop kit
    can build and lint a plugin that loads into this host's QGroundControl, and `qmllint`
    exists only there. `system` is `sys.platform`; `machine` is `platform.machine()`.
    """
    arm = machine.lower() in {"arm64", "aarch64"}
    if system == "darwin":
        return kit == "macos"
    if system.startswith("linux"):
        return kit == ("gcc_arm64" if arm else "gcc_64")
    if system == "win32":
        return re.fullmatch(r"msvc\d{4}_arm64" if arm else r"msvc\d{4}_64", kit) is not None
    return False


def choose_qt_prefix(candidates: Sequence[Path], system: str, machine: str) -> Path:
    """The newest desktop kit among `<qt>/<version>/<kit>` prefixes, or an error.

    Ambiguity is an error: two desktop kits at the newest version (two MSVC years, or the
    same kit under two install roots) mean the choice is the user's, and a silent pick
    would build and lint against a Qt the plugin will not run on.
    """
    desktop = [path for path in candidates if is_desktop_kit(path.name, system, machine)]
    if not desktop:
        seen = ", ".join(sorted(f"{path.parent.name}/{path.name}" for path in candidates))
        raise GateError(
            f"no desktop Qt kit for this host ({system}, {machine}) among: {seen or 'none'}; "
            f"pass --qt-root or set QT_ROOT"
        )
    # Version-ordered, not lexicographic: '6.9.0' sorts after '6.11.1' as a string, so a
    # developer keeping an older Qt beside a newer one would silently have every run built,
    # staged and linted against the old one.
    newest = max(version_key(path.parent.name) for path in desktop)
    top = sorted(path for path in desktop if version_key(path.parent.name) == newest)
    if len(top) > 1:
        raise GateError(
            "more than one desktop Qt kit at the newest version; pass --qt-root or set "
            "QT_ROOT to choose:\n  " + "\n  ".join(str(path) for path in top)
        )
    return top[0]


def qt_install_roots() -> list[Path]:
    """Where Qt's installer puts a kit tree: `~/Qt`, and `C:\\Qt` on Windows."""
    roots = [Path.home() / "Qt"]
    if is_windows():
        roots.append(Path(os.environ.get("SYSTEMDRIVE", "C:") + "\\") / "Qt")
    return roots


def resolve_qt_root(explicit: str | None) -> Path:
    if explicit:
        root = Path(explicit).expanduser()
    elif os.environ.get("QT_ROOT"):
        root = Path(os.environ["QT_ROOT"]).expanduser()
    else:
        candidates = [
            path
            for base in qt_install_roots()
            for path in base.glob("*/*")
            if (path / "lib" / "cmake" / "Qt6").is_dir()
        ]
        root = choose_qt_prefix(candidates, sys.platform, platform.machine())
    if not (root / "lib" / "cmake" / "Qt6" / "qt.toolchain.cmake").is_file():
        raise GateError(f"{root} is not a Qt prefix (no lib/cmake/Qt6/qt.toolchain.cmake)")
    return root


def resolve_qmllint(qt_root: Path) -> Path:
    override = os.environ.get("QMLLINT")
    qmllint = (
        Path(override)
        if override
        else qt_root / "bin" / ("qmllint.exe" if is_windows() else "qmllint")
    )
    if not os.access(qmllint, os.X_OK):
        raise GateError(f"qmllint not executable at {qmllint} (set QMLLINT)")
    return qmllint


def find_qgc_build_dir(plugin_root: Path) -> Path | None:
    """A QGC build dir to self-install the SDK from — a dev-loop convenience only.

    Nothing outside this function may assume a QGC source tree exists; that invariant is
    the whole point of the gate.
    """
    for parent in plugin_root.resolve().parents:
        if not (parent / "src" / "PluginAPI").is_dir():
            continue
        # Most recently configured wins, by the cache file's own mtime — this host keeps
        # several non-interchangeable build dirs (a CLI one and per-kit ones), and picking
        # by name would silently install the SDK from whichever sorts last.
        candidates = [parent / "build-test", *(parent / "build").glob("*")]
        configured = [c for c in candidates if (c / "CMakeCache.txt").is_file()]
        if configured:
            return max(configured, key=lambda c: (c / "CMakeCache.txt").stat().st_mtime)
    return None


def read_sdk_host_identity(sdk_prefix: Path) -> tuple[str, str, bool]:
    """APP_NAME / ORG_NAME / STABLE_BUILD, as the SDK's own CMake config exports them."""
    matches = list(sdk_prefix.glob("lib/cmake/QGCPluginAPI/QGCPluginAPIConfig.cmake"))
    if not matches:
        raise GateError(f"{sdk_prefix} has no QGCPluginAPIConfig.cmake to read host identity from")
    text = matches[0].read_text(encoding="utf-8")

    def value(name: str) -> str:
        match = re.search(rf'^set\({name}\s+"([^"]*)"\)', text, re.MULTILINE)
        if match is None:
            raise GateError(f"{matches[0]} does not export {name}")
        return match.group(1)

    stable = value("QGCPluginAPI_STABLE_BUILD").upper()
    return (
        value("QGCPluginAPI_APP_NAME"),
        value("QGCPluginAPI_ORG_NAME"),
        stable in {"ON", "TRUE", "1", "YES", "Y"},
    )


def link_path(origin: Path, link: Path) -> None:
    """Make `link` resolve to `origin`: a symlink, or on Windows what that host allows.

    Creating a symlink on Windows needs a privilege most accounts lack. A directory falls
    back to a junction, which needs none and which the QML import path follows the same
    way. A file falls back to a copy. Anything else is an error: an import path that is
    missing a module would fail every plugin for the wrong reason.
    """
    try:
        os.symlink(origin, link)
        return
    except OSError as exc:
        if not is_windows():
            raise GateError(f"cannot link {link} to {origin}: {exc}") from exc
    if origin.is_dir():
        returncode, output = Runner(verbose=False).capture(
            "cmd", "/c", "mklink", "/J", str(link), str(origin)
        )
        if returncode != 0:
            raise GateError(f"cannot make a junction {link} to {origin}:\n{output}")
    else:
        try:
            shutil.copy2(origin, link)
        except OSError as exc:
            raise GateError(f"cannot copy {origin} to {link}: {exc}") from exc


def stage_guaranteed_qt_qml(qt_root: Path, destination: Path) -> Path:
    """Symlink the guaranteed Qt QML modules into an import path of exactly that set.

    Combined with `qmllint --bare`, this is what isolates the gate from the developer's own
    Qt install: a module that is physically present but not guaranteed simply is not on the
    path, so importing it fails here the same way it fails where the host is built.
    """
    destination.mkdir(parents=True, exist_ok=True)
    source = qt_root / "qml"
    if not source.is_dir():
        raise GateError(f"{qt_root} has no qml/ directory to stage a guaranteed subset from")
    staged = 0
    for name in (*GUARANTEED_QML_MODULES, *GUARANTEED_QML_SUPPORT_FILES):
        origin = source / name
        if origin.exists():
            link_path(origin, destination / name)
            staged += 1
    if staged == 0:
        raise GateError(
            f"none of the guaranteed QML modules exist under {source} — the lint import "
            f"path would be empty and every plugin would fail for the wrong reason"
        )
    return destination


# --- The gate ------------------------------------------------------------------------------------


@dataclass
class GateContext:
    manifest: Manifest
    work_dir: Path
    scratch_plugin: Path
    build_dir: Path
    sdk_prefix: Path
    qt_root: Path
    qmllint: Path
    runner: Runner
    parallel: int
    dumpbin: str | None = None
    """The dumpbin executable, set on Windows only; the marker axis reads exports with it."""
    qml_import_paths: list[Path] = field(default_factory=list)
    linted_file_count: int | None = None
    """None when the QML axis was declared N/A — not the same as having linted nothing."""
    tests_registered: int | None = None
    build_marker: str | None = None
    """The marker the standalone artifact ends the run carrying."""
    platform_key: str | None = None
    """The SDK's platform key. An android-* key makes this a cross-build."""
    host_qt_root: Path | None = None
    """The desktop kit of an Android cross-build: qmllint, the QML allowlist and QT_HOST_PATH."""
    nm: str | Path = "nm"
    """The symbol reader. The NDK's llvm-nm on Android."""
    controls_run: int = 0
    """How many negative controls actually ran. The closing summary claims they all went
    red; that claim has to be counted, not assumed, since an axis declared N/A takes its
    controls with it."""


def is_android_build(context: GateContext) -> bool:
    return is_android_key(context.platform_key)


def copy_plugin_to_scratch(plugin_root: Path, destination: Path) -> None:
    # Anchored to the plugin root, never matched by name at any depth: a bare `build`
    # exclusion would quietly drop a real source directory that happened to be named
    # build/, and the gate would then verify a plugin that is not the one that ships.
    top_level = plugin_root.resolve()

    def ignore(directory: str, names: list[str]) -> set[str]:
        if Path(directory).resolve() != top_level:
            return set()
        return {name for name in names if _is_excluded_dir(name)}

    shutil.copytree(plugin_root, destination, ignore=ignore, symlinks=True)
    for parent in destination.resolve().parents:
        if (parent / "src" / "PluginAPI").is_dir():
            raise GateError(
                f"the scratch tree still sits inside a QGC checkout ({parent}) — the gate "
                f"would be meaningless"
            )


def generator_args(
    env: dict[str, str] | None = None, which: Callable[[str], str | None] = shutil.which
) -> list[str]:
    """`-G Ninja` when the caller chose no generator and Ninja is installed.

    The default generator differs per host (Makefiles here, Visual Studio on Windows), and
    the marker-regeneration check is sensitive to that. An explicit CMAKE_GENERATOR in the
    environment is the caller's choice and is left alone.
    """
    if (env if env is not None else os.environ).get("CMAKE_GENERATOR"):
        return []
    return ["-G", "Ninja"] if which("ninja") else []


def configure_command(
    build_dir: Path,
    source: Path,
    sdk_prefix: Path,
    qt_root: Path,
    env: dict[str, str] | None,
    *,
    android_key: str | None = None,
    host_qt_root: Path | None = None,
) -> list[str | Path]:
    """The standalone configure command, shared by the real build and the negative control.

    An android-* key adds the cross-build's inputs. `CMAKE_PREFIX_PATH` does not reach the SDK
    under the Android toolchain (it limits the find roots), so the SDK's package dir is passed
    as `QGCPluginAPI_DIR` and the prefix path is left out.
    """
    toolchain = f"-DCMAKE_TOOLCHAIN_FILE={qt_root / 'lib' / 'cmake' / 'Qt6' / 'qt.toolchain.cmake'}"
    if is_android_key(android_key):
        assert android_key is not None
        if host_qt_root is None:
            raise GateError("an Android configure needs the host Qt kit (QT_HOST_PATH)")
        return [
            "cmake",
            *generator_args(env),
            "-B",
            build_dir,
            "-S",
            source,
            f"-DCMAKE_BUILD_TYPE={BUILD_CONFIG}",
            toolchain,
            f"-DQT_HOST_PATH={host_qt_root}",
            f"-DQT_ANDROID_ABIS={android_kit_for_key(android_key)[1]}",
            f"-DQGCPluginAPI_DIR={sdk_prefix / 'lib' / 'cmake' / 'QGCPluginAPI'}",
        ]
    command: list[str | Path] = [
        "cmake",
        *generator_args(env),
        "-B",
        build_dir,
        "-S",
        source,
        f"-DCMAKE_PREFIX_PATH={sdk_prefix};{qt_root}",
        toolchain,
    ]
    if is_windows():
        # A single-config generator (Ninja) needs the configuration at configure time; a
        # multi-config one ignores it and takes --config at build time.
        command.append(f"-DCMAKE_BUILD_TYPE={BUILD_CONFIG}")
    return command


def build_command(build_dir: Path | str, parallel: int, *extra: str) -> list[str | Path]:
    return [
        "cmake",
        "--build",
        build_dir,
        *extra,
        "--config",
        BUILD_CONFIG,
        "--parallel",
        str(parallel),
    ]


def configure_and_build(context: GateContext) -> Path:
    step("Configuring standalone (find_package(QGCPluginAPI), no QGC source present)")
    context.runner.check(
        "standalone configure",
        *configure_command(
            context.build_dir,
            context.scratch_plugin,
            context.sdk_prefix,
            context.qt_root,
            context.runner.env,
            android_key=context.platform_key,
            host_qt_root=context.host_qt_root,
        ),
    )
    step("Building standalone (plugin and every test target)")
    context.runner.check("standalone build", *build_command(context.build_dir, context.parallel))
    return find_built_artifact(context.build_dir, context.manifest.artifact_name)


def run_test_axis(context: GateContext) -> None:
    axis = context.manifest.tests
    if is_android_build(context):
        # Not the manifest's call: no manifest can make an Android binary run on this host.
        step(f"Test axis N/A on {context.platform_key}: {ANDROID_TESTS_NA_REASON}")
        return
    if not axis.enabled:
        step(f"Test axis declared N/A: {axis.reason}")
        # "Declared N/A" is a claim, and this gate does not take claims on trust. If the
        # standalone build registered tests after all, the reason is stale and the suite is
        # going unrun — the same silent reduction as a missing key, just written down.
        _, listing = context.runner.capture("ctest", "--test-dir", str(context.build_dir), "-N")
        registered = parse_ctest_total(listing)
        if registered:
            raise GateError(
                f"the test axis is declared N/A, but the standalone build registered "
                f"{registered} test(s) — they would never be run"
            )
        return
    step("Running the test suite standalone")
    if axis.cmake_lists is None or axis.count_pattern is None:
        raise ManifestError("tests.enabled is true without cmake_lists and count_pattern")
    cmake_lists = context.scratch_plugin / axis.cmake_lists
    if not cmake_lists.is_file():
        raise GateError(f"tests.cmake_lists names {axis.cmake_lists}, which does not exist")
    expected = expected_test_count(cmake_lists.read_text(encoding="utf-8"), axis.count_pattern)
    _, listing = context.runner.capture("ctest", "--test-dir", str(context.build_dir), "-N")
    found = parse_ctest_total(listing)
    if found != expected:
        raise GateError(
            f"standalone ctest registered {found} tests, expected {expected} — a suite that "
            f"isn't there cannot pass"
        )
    print(f"{expected} test targets registered standalone.")
    context.tests_registered = expected
    context.runner.check(
        "standalone tests",
        "ctest",
        "--test-dir",
        str(context.build_dir),
        "-C",
        BUILD_CONFIG,
        "--output-on-failure",
    )


def run_elf_axis(context: GateContext, artifact: Path) -> None:
    """Android only: the artifact is an NDK-built ELF for the key's machine with 16 KB pages."""
    key = context.platform_key
    if not is_android_build(context) or key is None:
        return
    step(f"ELF check: machine, Android mark and 16 KB alignment for {key}")
    alignments = check_android_elf(artifact, key)
    print(f"{artifact.name}: machine and Android mark match {key}; PT_LOAD align {alignments}.")
    # The check passing proves nothing until it is seen failing. This asks the same function
    # about the same file under the Linux key, which must refuse an Android library.
    linux_key = "linux-" + key.partition("-")[2]
    try:
        pack_plugin.check_binary_matches_key(artifact, linux_key)
    except pack_plugin.PackError as exc:
        if "Android (bionic) binary" not in str(exc):
            raise GateError(f"ELF control failed for the wrong reason: {exc}") from exc
    else:
        raise GateError(
            f"ELF control: the Android library was accepted under '{linux_key}', so the mark "
            f"check cannot tell the two libcs apart"
        )
    context.controls_run += 1
    print(f"OK — the same file is refused under {linux_key}, as an Android (bionic) binary.")


def run_forbidden_symbol_axis(context: GateContext, artifact: Path) -> None:
    axis = context.manifest.forbidden_symbols
    if not axis.enabled:
        step(f"Forbidden-symbol axis declared N/A: {axis.reason}")
        return
    if is_windows():
        step(f"Forbidden-symbol axis N/A on Windows: {FORBIDDEN_SYMBOLS_NA_ON_WINDOWS}")
        return
    step(f"Undefined-symbol check on the standalone artifact ({axis.reason})")

    # ELF: read the dynamic table, since a shared object's static symtab is routinely
    # stripped and `nm -u` would then report "no symbols" and exit 1. Mach-O has no such
    # split, and macOS nm rejects -D. Windows has no nm; it takes the N/A branch above.
    # An Android library is ELF whatever the host is, and is read with the NDK's llvm-nm.
    nm_flags = (
        ["-u"] if sys.platform == "darwin" and not is_android_build(context) else ["-D", "-u"]
    )

    def nm(path: Path) -> tuple[int, str]:
        return context.runner.capture(context.nm, *nm_flags, str(path))

    check_forbidden_symbols(artifact, axis.patterns, nm)
    print("No forbidden undefined symbols.")


def run_build_marker_axis(context: GateContext, artifact: Path) -> None:
    step("Build marker: the standalone artifact reports which build is running")

    # Defined symbols this time, not undefined ones. ELF: the dynamic table, since a
    # shared object's static symtab is routinely stripped. Mach-O has no such split and
    # macOS nm rejects -D. Windows reads the export table with dumpbin.
    darwin_nm = sys.platform == "darwin" and not is_android_build(context)
    nm_flags = ["-gU"] if darwin_nm else ["-D", "--defined-only"]

    def nm(path: Path) -> tuple[int, str]:
        return context.runner.capture(context.nm, *nm_flags, str(path))

    source = find_build_marker_source(context.build_dir)
    first = parse_build_marker_source(source.read_text(encoding="utf-8"))
    if is_windows():
        if context.dumpbin is None:
            raise GateError("the build-marker axis ran on Windows with no dumpbin resolved")
        check_marker_symbol_exported(
            artifact,
            dumpbin_export_lister(context.runner.capture, context.dumpbin),
            exact_names=True,
            tool="dumpbin",
        )
    else:
        check_marker_symbol_exported(artifact, nm)
    check_marker_embedded(artifact, first, "the standalone build")
    print(f"{BUILD_MARKER_SYMBOL} exported, and this build's marker is in the artifact: {first}")

    # ...and it must be *this* build's marker, not a value frozen at first configure. The
    # generator script is one of the marker's own declared dependencies, so touching it is
    # the cheapest input change that must produce a new marker: one recompile and a relink.
    # What this proves is that the custom command is actually wired into the standalone
    # build — the half U1b adds. That the dependency SET is complete is the in-tree arm's
    # own proof (PluginLoaderGateTest), over the same shared generator.
    script = build_marker_script_for(source)
    wait_for_next_mtime_tick()
    os.utime(script, None)
    context.runner.check(
        "rebuild after touching the marker generator",
        *build_command(str(context.build_dir), context.parallel),
    )
    second = parse_build_marker_source(source.read_text(encoding="utf-8"))
    if second == first:
        raise GateError(
            f"the build marker is unchanged ({first}) after one of its declared dependencies "
            f"changed — it names whichever build happened to run first, which makes it "
            f"useless for the case it exists to detect"
        )
    check_marker_embedded(artifact, second, "after regenerating the marker")
    check_marker_not_embedded(artifact, first, "after regenerating the marker")
    context.build_marker = second
    print(f"Marker changes with the build: {first} -> {second}")


# Some build tools compare file times at one-second resolution (GNU make 3.81, which macOS
# ships). The first build compiles the marker source and the touch below regenerates it,
# usually inside one second of each other, and the tool then sees the new source as no
# newer than its object file and skips the recompile. Waiting past a whole second before the
# touch makes the order visible at any resolution.
MTIME_TICK_SECONDS = 1.1


def wait_for_next_mtime_tick(sleep: Callable[[float], None] = time.sleep) -> None:
    sleep(MTIME_TICK_SECONDS)


def find_plugin_qrc(scratch_plugin: Path, artifact_name: str) -> Path:
    qrc = scratch_plugin / f"{artifact_name}.qrc"
    if not qrc.is_file():
        raise GateError(
            f"no {qrc.name} beside the plugin's CMakeLists.txt — the QML axis reads the "
            f"resource file named after the artifact"
        )
    return qrc


def stage_flat_qml(context: GateContext) -> tuple[Path, dict[str, str]]:
    """Rebuild the flat resource layout the plugin actually ships, in a scratch dir."""
    qrc = find_plugin_qrc(context.scratch_plugin, context.manifest.artifact_name)
    flat_map = flatten_qml_entries(parse_qrc(qrc.read_text(encoding="utf-8")))
    sources = find_qml_sources(context.scratch_plugin, context.manifest.qml.source_roots)
    flat_sources = exclude_module_sources(sources, context.manifest.qml.modules)
    check_qrc_closure(flat_map.values(), flat_sources, context.scratch_plugin)

    flat_dir = context.work_dir / "flat-qml"
    flat_dir.mkdir(parents=True, exist_ok=True)
    for alias, source in flat_map.items():
        if "/" in alias or "\\" in alias:
            raise GateError(
                f"the .qrc alias {alias!r} has a directory component — every .qml must be "
                f"aliased to a bare filename, or siblings do not resolve at runtime"
            )
        shutil.copy2(context.scratch_plugin / source, flat_dir / alias)
    return flat_dir, flat_map


def build_qml_import_paths(context: GateContext) -> list[Path]:
    # The lint runs on the host, so the allowlist comes from the host kit: an Android kit's
    # qml/ holds the target's modules, and qmllint cannot load them.
    lint_qt = context.host_qt_root or context.qt_root
    paths = [stage_guaranteed_qt_qml(lint_qt, context.work_dir / "qt-qml-allowlist")]
    published = context.sdk_prefix / "qml"
    if not (published / "QGroundControl" / "PluginUI").is_dir():
        raise GateError(f"{context.sdk_prefix} publishes no QML module under qml/QGroundControl")
    paths.append(published)

    declared: list[tuple[str, str]] = []
    if context.manifest.qml.own_module is not None:
        declared.append((context.manifest.qml.own_module, "qml.own_module"))
    for module in context.manifest.qml.modules:
        declared.append((module.uri, f"qml.modules ({module.uri})"))

    if declared:
        # Stage only the declared modules, never the directory holding them: in-tree that
        # directory is the host build's whole qml/ tree, and putting it on the import path
        # would silently restore every base module the gate exists to keep off it.
        stage = context.work_dir / "own-module"
        staged: list[Path] = []
        # Shallowest URI first: a nested module (QGroundControl.Acme.Foundation) generates
        # its metadata *inside* its parent's directory (QGroundControl.Acme), so staging
        # the parent already exposes it. Symlinking both would try to create a symlink at a
        # path that already exists as a real directory reached through the parent's symlink.
        for uri, where in sorted(declared, key=lambda pair: pair[0].count(".")):
            relative = Path(*uri.split("."))
            generated = context.build_dir / "qml" / relative
            if not generated.is_dir():
                raise GateError(
                    f"{where} declares {uri}, but the standalone build generated no module "
                    f"metadata at {generated} — the plugin's own QML would not resolve"
                )
            if any(relative == parent or parent in relative.parents for parent in staged):
                continue
            (stage / relative).parent.mkdir(parents=True, exist_ok=True)
            link_path(generated, stage / relative)
            staged.append(relative)
        paths.append(stage)
    return paths


def stage_qml_modules(context: GateContext) -> tuple[list[Path], dict[str, str]]:
    """Every .qml the plugin ships through a real QML module, as the build's module copy.

    Unlike the flat prefix, a module file resolves its siblings and the module import path
    by its own directory, so it needs no flattening. It is linted from the build's module
    directory, beside the generated qmldir: from Qt 6.12, qmllint rejects a `pragma
    Singleton` file whose directory has no qmldir declaring it, and a module declares its
    singletons through CMake, so the source directory has none. Returns the copies and a
    copy -> source path map, so the output still names the source files. Closes each module
    over its own generated qmldir first (check_module_closure), which is what actually
    closes the S1' blind spot: without it, a file excluded from the flat closure (because it
    lives in a module) but never checked against anything else would be shipped nowhere and
    linted by nothing.
    """
    modules = context.manifest.qml.modules
    files: list[Path] = []
    source_of: dict[str, str] = {}
    for module in modules:
        sources = find_qml_sources(context.scratch_plugin, [module.source_dir])
        # A sibling module's source_dir can legitimately nest inside this one's (a module
        # directory is walked in full by find_qml_sources, so it would otherwise pick up a
        # nested module's own files too, and this module's generated qmldir — which knows
        # nothing about the nested module — would then see them as undeclared).
        others = [other for other in modules if other is not module]
        sources = exclude_module_sources(sources, others)
        relative = Path(*module.uri.split("."))
        qmldir = context.build_dir / "qml" / relative / "qmldir"
        if not qmldir.is_file():
            raise GateError(
                f"qml.modules declares {module.uri}, but the standalone build generated no "
                f"qmldir at {qmldir} — the plugin's own QML module would not resolve"
            )
        check_module_closure(
            module.uri, module.source_dir, sources, qmldir.read_text(encoding="utf-8")
        )
        for source in sources:
            source_path = context.scratch_plugin / source
            copy = qmldir.parent / Path(source).relative_to(module.source_dir)
            # A stale or missing copy would lint something other than the source.
            if not copy.is_file() or copy.read_bytes() != source_path.read_bytes():
                raise GateError(
                    f"{module.uri}: the build's module copy of {source} is missing or differs "
                    f"from the source ({copy})"
                )
            files.append(copy)
            source_of[str(copy)] = str(source_path)
    return files, source_of


def run_qmllint(context: GateContext, files: Sequence[Path]) -> tuple[int, str]:
    command: list[str | Path] = [
        context.qmllint,
        # "do not include default import directories": without this, a module that is
        # physically installed in the developer's Qt resolves even though the SDK does not
        # guarantee it, and the gate goes green on a dependency CI cannot satisfy.
        "--bare",
        # qmllint's default severity for these is "warning", which prints but exits 0.
        "--import",
        "error",
        "--unresolved-type",
        "error",
    ]
    for path in context.qml_import_paths:
        command += ["-I", path]
    command += list(files)
    return context.runner.capture(*command)


@dataclass(frozen=True)
class QmlLintResult:
    returncode: int
    output: str
    """Already unflattened back to real source paths — triage patterns are matched against
    this, so a pattern written from what the log shows is the pattern that works."""
    error_lines: list[str]
    syntax_lines: list[str]
    unaccepted: list[str]
    unused: list[TriageEntry]


def replace_path(text: str, path: PurePath, replacement: str) -> str:
    """Replace a path in tool output in either spelling the tool may print it.

    qmllint prints the path as it received it on macOS and Linux, but on Windows it prints
    forward slashes, so the backslash spelling alone never matches and the diagnostics
    keep temp-directory paths that no triage pattern was written against.
    """
    for spelling in {str(path), path.as_posix()}:
        text = text.replace(spelling, replacement)
    return text


def lint_qml_set(
    context: GateContext,
    files: Sequence[Path],
    flat_map: dict[str, str] | None = None,
    module_map: dict[str, str] | None = None,
) -> QmlLintResult:
    returncode, output = run_qmllint(context, files)
    if flat_map:
        flat_dir = files[0].parent if files else None
        if flat_dir is not None:
            for alias, source in flat_map.items():
                output = replace_path(output, flat_dir / alias, source)
    if module_map:
        # Longest first, so one copy's path never rewrites the prefix of another's.
        for copy in sorted(module_map, key=len, reverse=True):
            output = replace_path(output, Path(copy), module_map[copy])
    unaccepted, unused = triage_qmllint_output(output, context.manifest.qml.accepted_triage)
    return QmlLintResult(
        returncode=returncode,
        output=output,
        error_lines=qmllint_error_lines(output),
        syntax_lines=qmllint_syntax_lines(output),
        unaccepted=unaccepted,
        unused=unused,
    )


def run_qml_axis(context: GateContext) -> tuple[Path, dict[str, str]] | None:
    if not context.manifest.qml.enabled:
        # The two QML negative controls go with it: they exist to prove this axis can go
        # red, and a control for an axis that isn't running proves nothing.
        step(f"QML axis declared N/A: {context.manifest.qml.reason}")
        # And, as with the test axis, the claim is checked rather than believed — turning
        # this axis off is how a plugin would skip the lint, the two-way .qrc closure and
        # both QML controls at once.
        stray = find_qml_sources(context.scratch_plugin, ["."])
        if stray:
            raise GateError(
                "the QML axis is declared N/A, but the plugin ships QML:\n  " + "\n  ".join(stray)
            )
        return None
    step("Linting QML against the published module and the guaranteed Qt subset only")
    flat_dir, flat_map = stage_flat_qml(context)
    context.qml_import_paths = build_qml_import_paths(context)
    module_files, module_map = stage_qml_modules(context)
    files = [flat_dir / alias for alias in sorted(flat_map)] + module_files
    context.linted_file_count = len(files)

    result = lint_qml_set(context, files, flat_map, module_map)
    print(result.output)

    if result.syntax_lines:
        # Never triageable, and checked before anything else: a file qmllint could not parse
        # produces no `Error:` line at all, so a verdict read off the error lines alone calls
        # it clean.
        raise GateError(
            "qmllint could not parse QML the plugin ships:\n  " + "\n  ".join(result.syntax_lines)
        )
    if result.returncode != 0 and not result.error_lines:
        # The backstop for anything outside both taxonomies — qmllint itself failing to run,
        # a future diagnostic class, a bad option. A non-zero exit that nothing accounts for
        # is a gate that does not know what it measured.
        raise GateError(
            f"qmllint exited {result.returncode} with no diagnostic this gate recognises — "
            f"the failure is outside the taxonomy triage reasons about:\n{result.output}"
        )
    if result.unaccepted:
        raise GateError(
            "qmllint found error(s) outside the accepted triage list:\n  "
            + "\n  ".join(result.unaccepted)
        )
    if result.unused:
        raise GateError(
            "accepted-triage entries that matched nothing in this run:\n  "
            + "\n  ".join(f"{entry.pattern} ({entry.reason})" for entry in result.unused)
            + "\nDelete them — a triage list that only grows silently swallows real "
            "diagnostics."
        )
    print(f"qmllint clean ({len(files)} files; known-accepted findings excluded).")
    return flat_dir, flat_map


def run_missing_dependency_control(context: GateContext) -> None:
    axis = context.manifest.missing_dependency_control
    if not axis.enabled:
        step(f"Negative control (missing SDK dependency) declared N/A: {axis.reason}")
        return
    if axis.sdk_subpath is None or axis.build_target is None or axis.expected_pattern is None:
        raise ManifestError(
            "missing_dependency_control.enabled is true without sdk_subpath, build_target "
            "and expected_pattern"
        )
    step(f"Negative control: the C++ axis fails without {axis.sdk_subpath}")
    if not (context.sdk_prefix / axis.sdk_subpath).exists():
        raise GateError(
            f"missing_dependency_control names {axis.sdk_subpath}, which the SDK does not "
            f"contain — removing it would remove nothing and the control would test nothing"
        )
    crippled = context.work_dir / "sdk-without-dependency"
    removed = Path(axis.sdk_subpath)

    def ignore(directory: str, names: list[str]) -> set[str]:
        try:
            relative = Path(directory).resolve().relative_to(context.sdk_prefix.resolve())
        except ValueError:
            return set()
        return {name for name in names if relative / name == removed}

    shutil.copytree(context.sdk_prefix, crippled, ignore=ignore, symlinks=True)

    build = context.work_dir / "neg-build"
    returncode, output = context.runner.capture(
        *configure_command(
            build,
            context.scratch_plugin,
            crippled,
            context.qt_root,
            context.runner.env,
            android_key=context.platform_key,
            host_qt_root=context.host_qt_root,
        )
    )
    if returncode == 0:
        # Either layer may catch it and which one is not the point — only that the failure
        # is about the missing dependency. Asserting one specific stage would make this
        # control fail on a packaging improvement.
        returncode, build_output = context.runner.capture(
            *build_command(str(build), context.parallel, "--target", axis.build_target)
        )
        output += build_output
    assert_control_failed(
        "negative control (missing SDK dependency)", returncode, output, axis.expected_pattern
    )
    context.controls_run += 1
    print("OK — failed as designed, on the missing dependency.")


def run_unpublished_type_control(context: GateContext) -> None:
    step("Negative control: the QML axis rejects a type outside the published subset")
    fixture = context.work_dir / "UnpublishedTypeControl.qml"
    fixture.write_text(
        "import QtQuick\n"
        "import QGroundControl.PluginUI\n"
        "\n"
        f"Item {{ {UNPUBLISHED_TYPE_FIXTURE} {{}} }}\n",
        encoding="utf-8",
    )
    returncode, output = run_qmllint(context, [fixture])
    assert_control_failed(
        "negative control (unpublished type)",
        returncode,
        output,
        rf"{UNPUBLISHED_TYPE_FIXTURE} was not found",
    )
    # ...and rejected for the right reason. When a module fails to import outright, qmllint
    # reports "<Type> was not found" for every type in it — so without this second assertion
    # the control would still go green if the published module stopped being published at
    # all, while claiming to have tested the subset boundary inside a module that resolves.
    if "Failed to import QGroundControl.PluginUI" in output:
        raise GateError(
            "the unpublished-type control was rejected only because the whole published "
            "module failed to import — it proves nothing about the subset boundary.\n" + output
        )
    context.controls_run += 1
    print("OK — unpublished type rejected, from inside a module that resolves.")


def run_base_module_reach_control(
    context: GateContext, flat_dir: Path, flat_map: dict[str, str]
) -> None:
    step("Negative control: the QML axis rejects a reach back into a base QGC module")
    # Routed through the same lint path the real axis uses — its import paths, its error
    # extraction, its triage — because a control that calls qmllint directly tests
    # everything except the thing under test. A triage class widened by accident leaves the
    # real gate green while a raw-qmllint control still goes red.
    targets = sorted(flat_dir.glob("*.qml"))
    if not targets:
        raise GateError("no staged QML to inject a base-module reach into")
    target = targets[0]
    original = target.read_text(encoding="utf-8")
    target.write_text(inject_import(original, BASE_MODULE_REACH_IMPORT), encoding="utf-8")
    try:
        result = lint_qml_set(context, targets, flat_map)
        # Assert on the gate's VERDICT, not on qmllint's raw output. Neither of the raw
        # signals is evidence on its own: for any plugin with a triage entry the exit code is
        # non-zero on every run by construction (an entry that matches nothing is itself a
        # failure), and the module name appears in the output whenever qmllint echoes a
        # source line — including a merely-unused import that resolved fine. Reduced to the
        # unaccepted set, both assertions mean what they say: the reach was rejected, and it
        # was rejected as an unaccepted error rather than triaged away.
        assert_control_failed(
            "negative control (base-module reach)",
            1 if result.unaccepted else 0,
            "\n".join(result.unaccepted) or result.output,
            re.escape(BASE_MODULE_REACH_IMPORT),
        )
    finally:
        target.write_text(original, encoding="utf-8")
    context.controls_run += 1
    print("OK — base-module import rejected by the gate's own lint path.")


def deploy(context: GateContext, artifact: Path) -> Path:
    step("Deploying the standalone-built plugin")
    app_name, org_name, stable = read_sdk_host_identity(context.sdk_prefix)
    destination = host_plugin_dir(app_name, org_name, stable)
    destination.mkdir(parents=True, exist_ok=True)
    shutil.copy2(artifact, destination / artifact.name)
    print(f"Deployed to: {destination}")
    return destination


def prepare_work_dir(work_dir: Path) -> None:
    """Create --work, or accept it if it is an empty directory. Never deletes anything."""
    if work_dir.exists() and (not work_dir.is_dir() or any(work_dir.iterdir())):
        raise GateError(
            f"--work {work_dir} already exists and is not an empty directory; "
            "name a new one, or delete it first"
        )
    work_dir.mkdir(parents=True, exist_ok=True)


def run_gate(args: argparse.Namespace) -> int:
    plugin_root = Path(args.plugin).expanduser().resolve()
    if not plugin_root.is_dir():
        raise GateError(f"{plugin_root} is not a directory")
    manifest = load_manifest(plugin_root)

    if not (plugin_root / "CMakeLists.txt").is_file():
        raise GateError(f"no CMakeLists.txt in {plugin_root}")
    step("Checking declared Qt components against the SDK's guaranteed set")
    cmake_texts = "\n".join(
        path.read_text(encoding="utf-8") for path in find_cmake_lists(plugin_root)
    )
    check_qt_components(manifest.qt_components, cmake_texts)
    print(f"Declared components all guaranteed: {', '.join(manifest.qt_components)}")

    if args.work:
        work_dir = Path(args.work).expanduser().resolve()
        prepare_work_dir(work_dir)
        temporary = None
    else:
        temporary = tempfile.mkdtemp(prefix="plugin-out-of-tree.")
        # Resolved like --work: qmllint resolves paths itself, and macOS puts the temp dir behind a symlink
        work_dir = Path(temporary).resolve()

    # Every child build runs against a scratch HOME. A plugin's CMake may deploy itself on
    # POST_BUILD — the dual-mode reference plugin does, and so does the in-tree helper it
    # mirrors — and verifying a plugin must not overwrite the copy the developer is actually
    # running, least of all with a deliberately crippled negative-control build. --deploy is
    # the only path to the real plugin dir, and it copies from here, afterwards, explicitly.
    sandbox_home = work_dir / "home"
    sandbox_home.mkdir(parents=True, exist_ok=True)
    child_env = dict(os.environ)
    child_env["HOME"] = str(sandbox_home)
    child_env["APPDATA"] = str(sandbox_home)
    runner = Runner(env=child_env)

    passed = False
    try:
        if args.sdk:
            sdk_prefix = Path(args.sdk).expanduser().resolve()
        else:
            build_dir = (
                Path(args.build_dir).resolve()
                if args.build_dir
                else find_qgc_build_dir(plugin_root)
            )
            if build_dir is None:
                raise GateError(
                    "no QGC build dir found to install the SDK from; pass --sdk or --build-dir"
                )
            step(f"Installing the QGCPluginSDK component from {build_dir}")
            sdk_prefix = work_dir / "sdk"
            runner.check(
                "installing the QGCPluginSDK component",
                "cmake",
                "--install",
                str(build_dir),
                "--component",
                "QGCPluginSDK",
                "--prefix",
                str(sdk_prefix),
            )
        if not (sdk_prefix / "include" / "QGCPluginAPI").is_dir():
            raise GateError(f"{sdk_prefix} is not a QGCPluginSDK prefix (no include/QGCPluginAPI)")

        # The SDK's key decides which Qt kits and which symbol reader this run needs, so the
        # toolchain is resolved only now that the SDK is known.
        platform_key = read_sdk_platform_key(sdk_prefix)
        qt_root = resolve_qt_root(args.qt_root)
        host_qt_root: Path | None = None
        nm_tool: str | Path = "nm"
        if is_android_key(platform_key):
            assert platform_key is not None
            if is_windows():
                raise GateError("an Android SDK is verified from a Linux or macOS host only")
            if args.deploy:
                raise GateError(
                    "--deploy copies a library into the host's runtime plugin dir; an Android "
                    "library does not belong there and never runs on this host"
                )
            qt_root = resolve_android_qt_root(qt_root, platform_key)
            host_qt_root = resolve_host_qt_root(args.host_qt_root, qt_root)
            nm_tool = find_ndk_llvm_nm()
            qmllint = resolve_qmllint(host_qt_root)
            print(
                f"Android cross-build for {platform_key}: Android kit {qt_root}, host kit "
                f"{host_qt_root}, symbols read by {nm_tool}"
            )
        else:
            if args.host_qt_root:
                raise GateError(
                    "--host-qt-root is for an Android SDK, but this SDK records no Android "
                    f"platform key (key: {platform_key or 'none recorded'})"
                )
            qmllint = resolve_qmllint(qt_root)
        dumpbin = require_dumpbin() if is_windows() else None

        step("Copying the plugin to a scratch tree with no QGroundControl source")
        scratch_plugin = work_dir / plugin_root.name
        copy_plugin_to_scratch(plugin_root, scratch_plugin)
        print(f"Scratch tree: {scratch_plugin}")

        context = GateContext(
            manifest=manifest,
            work_dir=work_dir,
            scratch_plugin=scratch_plugin,
            build_dir=scratch_plugin / "build-standalone",
            sdk_prefix=sdk_prefix,
            qt_root=qt_root,
            qmllint=qmllint,
            runner=runner,
            parallel=args.parallel,
            dumpbin=dumpbin,
            platform_key=platform_key,
            host_qt_root=host_qt_root,
            nm=nm_tool,
        )

        artifact = configure_and_build(context)
        run_elf_axis(context, artifact)
        run_test_axis(context)
        run_forbidden_symbol_axis(context, artifact)
        run_build_marker_axis(context, artifact)
        qml_result = run_qml_axis(context)
        run_missing_dependency_control(context)
        if qml_result is not None:
            run_unpublished_type_control(context)
            run_base_module_reach_control(context, *qml_result)

        deployed = deploy(context, artifact) if args.deploy else None

        if args.report_json:
            report = {
                "plugin": str(plugin_root),
                "artifact": str(artifact),
                "sdk_prefix": str(sdk_prefix),
                "platform_key": platform_key,
                "tests_registered": context.tests_registered,
                "build_marker": context.build_marker,
                "qml_files_linted": context.linted_file_count,
                "controls_run": context.controls_run,
                "deployed_to": str(deployed) if deployed else None,
            }
            Path(args.report_json).write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print(f"\nReport written to {args.report_json}")

        passed = True
        # The control count is stated, not assumed. Claiming "every negative control went
        # red" over a run where an N/A axis took its controls with it is the same class of
        # untrue-but-reassuring summary the whole gate exists to eliminate.
        print(
            f"\nOut-of-tree gate PASSED: built and inspected against {sdk_prefix} with no "
            f"QGC source present; {context.controls_run} negative control(s) ran and every "
            f"one went red as designed."
        )
        print(f"artifact={artifact}")
        return 0
    finally:
        if temporary is not None and passed and not args.keep:
            shutil.rmtree(temporary, ignore_errors=True)
        else:
            print(f"Scratch tree kept at: {work_dir}")


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__.splitlines()[0] if __doc__ else None,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("plugin", help="the plugin directory to verify")
    parser.add_argument("--sdk", help="an already-installed QGCPluginSDK prefix")
    parser.add_argument("--build-dir", help="a QGC build dir to self-install the SDK from")
    parser.add_argument(
        "--qt-root",
        help="Qt prefix; for an Android SDK, the Android kit "
        "(default: $QT_ROOT, else the newest desktop kit for this host "
        "under ~/Qt, or C:\\Qt on Windows; an ambiguous choice is an error)",
    )
    parser.add_argument(
        "--host-qt-root",
        help="Android SDKs only: the host's desktop Qt prefix (qmllint, QT_HOST_PATH); default "
        "is the desktop kit beside --qt-root. The NDK comes from $ANDROID_NDK_ROOT",
    )
    parser.add_argument(
        "--work",
        help="scratch directory, new or empty, kept after the run (default: a fresh temporary "
        "one, removed on success)",
    )
    parser.add_argument("--parallel", type=int, default=4, help="build jobs (default 4)")
    parser.add_argument(
        "--deploy",
        action="store_true",
        help="on success, copy the standalone artifact into the host's runtime plugin dir",
    )
    parser.add_argument("--keep", action="store_true", help="keep the scratch tree on success")
    parser.add_argument("--report-json", help="write a machine-readable result to this file")
    args = parser.parse_args(argv)

    try:
        return run_gate(args)
    except GateError as exc:
        print(f"\nGATE FAILED: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
