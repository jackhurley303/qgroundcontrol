# QGroundControl Plugin Architecture

This directory contains the **host side** of the plugin system: loader, manager, and
settings glue. The **plugin-facing types** (`QGCPlugin`, `QGCPluginInterface`,
`QGCReplayExtension`, `QGCHostServices`) live in [src/PluginAPI/](../PluginAPI/) — the
`QGCPluginAPI` shared library that forms the SDK boundary. Dependency arrows:
app → `QGCPluginAPI` ← plugins; nothing in `PluginAPI` includes anything from `src/`
outside itself.

## Architecture Overview

QGroundControl separates the **Core Plugin** (singleton managing core app behavior) from
**Runtime Plugins** (dynamically loaded extensions managed by `QGCPluginManager`).

### Core Components

#### `QGCCorePlugin` — Core Application Manager (Singleton)

Manages application-wide settings/options, default analyze pages, toolbar indicators,
MAVLink message routing, and custom map items/video receivers.

#### `PluginManifest` — Declared Identity/Compatibility ([PluginManifest.h](PluginManifest.h))

A pure value type parsed from a plugin's `qgcplugin.json`: `id` (reverse-DNS identity),
`name`, `version`, `vendor`, `description`, `tier` (`Qml`/`Sdk`/`Internal`), `apiVersion`,
`qmlApiVersion` (tier `Qml` only — the `QGroundControl` QML singleton tree's API level,
checked against the host's `QGCPluginQmlApiLevel` when declared), `hostVersionMin`/
`hostVersionMax` (half-open range, empty max = unbounded), `hostBuildId` (checked only
for `Internal` tier), and `contributes` (opaque here; parsed by `PluginContributions`,
see below). Two fields never come from `qgcplugin.json`: `qtVersion` and `debugBuild`
(tiers `Sdk`/`Internal`), which `readQtBuildFacts()` sets from the binary's Qt metadata
header. `validateForHost()` refuses a different Qt major or a newer Qt minor, and on
Windows a Debug/Release mismatch (`debugBuildCompatible()`). An unset field is unchecked.
`PluginManifest::fromJson()`/`fromMetaData()` and `validateForHost()` are pure functions:
no plugin code runs to produce or check a manifest.

#### `PluginContributions` — Declared Contributions ([PluginContributions.h](PluginContributions.h))

A pure value type parsed from the manifest's `contributes` object:
ready-made `QVariantMap`s for the tool menu entry, the fly/plan-view panels and the
fly-view map item (the
exact shapes the QML consumers read, keyed by `pluginId`), plus the
`replay`/`telemetryLogging` flags. `fromManifest(manifest, packageDir)` is a pure
function; a malformed `contributes` block fails inspection with a legible reason. URLs
are resolved against `packageDir` (empty for non-package plugins) per the URL rule
documented in the header and in [plugins/README.md](../../plugins/README.md).

#### `QGCPluginLoader` — Stateless Inspect/Activate Mechanism ([QGCPluginLoader.h](QGCPluginLoader.h))

A static utility, not a QObject — it holds no state between calls:

- `inspect(filePath)` reads `QPluginLoader::metaData()`, checks the IID, parses the
  embedded manifest, and validates it against the host — **without instantiating the
  plugin**. Returns a `PluginLoadInfo` in state `Discovered`, `Incompatible`, or `Failed`.
- `inspectPackage(packageDir)` reads `qgcplugin.json` directly (not via `QPluginLoader`
  metadata) from a package directory (D8): a package's identity/contributions always come
  from this sidecar file, never a binary's own embedded metadata. Tier `qml` requires no
  binary; other tiers resolve one binary under `bin/<platformKey>/` (`bin/macos-universal/` on macOS,
  which also accepts `bin/macos-*/`; `bin/<os>-<arch>/` elsewhere, exact key only) or fail legibly.
  That binary's Qt metadata header (read with `QPluginLoader::metaData()`, not loaded) is
  the one exception to the sidecar rule: it supplies `qtVersion` and `debugBuild`, so a
  plugin built with a newer Qt is `Incompatible` before the consent prompt.
- `inspectDirectories(dirs)` runs `inspect()` over every bare plugin file, and
  `inspectPackage()` over every child directory containing `qgcplugin.json`, found under
  the given directories (sorted by filename for deterministic duplicate-id resolution).
  Both forms are discovered side by side.
- `activate(info)` instantiates a plugin that passed inspection (`Discovered` →
  `Active`/`Failed`). A no-op for tier `Qml` (no binary — nothing to instantiate;
  `info.plugin` stays null).
- `defaultPluginPaths()` returns the platform's search directories.
- `hostInfo()` returns the running host's `HostInfo` (version from `QGC_APP_VERSION_STR`,
  `apiVersion` from `QGCPluginApiVersion`, `qmlApiVersion` from `QGCPluginQmlApiLevel`,
  build id from `QGC_GIT_HASH`, `qtVersion` from `qVersion()`, `debugBuild` from
  `QT_NO_DEBUG`), used to validate manifests.

Policy (which plugins are enabled, which get activated, record-keeping) is **not** the
loader's job — that's `QGCPluginManager`.

#### `PluginState` and `PluginLoadInfo`

```cpp
enum class PluginState {
    Discovered,     // Manifest read and validated; code has not run
    Incompatible,   // Manifest valid but rejected for this host (see errorString)
    Disabled,       // Valid but disabled by settings; never activated
    Active,         // Instantiated and running
    Failed,         // Metadata unreadable/invalid, or activation failed (see errorString)
    Quarantined,    // Skipped after a crash during a previous load attempt
    NeedsApproval,  // Discovered but requires explicit user consent before activation
};

struct PluginLoadInfo {
    QGCPlugin* plugin = nullptr;        // non-null only when state == Active and tier != Qml
    QString filePath;                   // binary path (bare dylib, or a package's resolved binary); the package dir itself for tier Qml
    QString packageDir;                 // non-empty for a package (dir with qgcplugin.json); empty for a bare dev-loop dylib
    PluginManifest manifest;            // valid unless state == Failed
    PluginContributions contributions;  // valid unless state == Failed
    PluginState state = PluginState::Failed;
    QString errorString;                // reason for Incompatible/Failed/Quarantined/NeedsApproval
};
```

`NeedsApproval` is set by `QGCPluginManager`'s trust gate (D10/D15, U3.3): every user-dir
plugin without a recorded consent digest — including one whose content changed since it
was approved — and, on macOS, any plugin whose manifest or resolved binary carries
`com.apple.quarantine`. Bundle-dir plugins (inside the app bundle or exe-adjacent
`plugins/`) are trusted and skip the consent check.

#### `QGCPluginManager` — Runtime Plugin Manager (Singleton) ([QGCPluginManager.h](QGCPluginManager.h))

Owns **one `PluginLoadInfo` record per discovered plugin, in any state** — not just the
active ones — plus the policy decisions: which get activated, and what each contributes
to QML (`toolMenuItems`, `flyViewPanelItems`, `planViewPanelItems`, `flyViewMapItems`,
`replayExtension`,
`hasLoggingController`). A disabled or incompatible plugin's record is populated entirely
from its manifest; its code never executes.

Key surface:

- `loadedPlugins()` — only `Active` records, minimal shape (`name`), for existing QML
  consumers.
- `knownPlugins()` — every record regardless of state, richer shape (`id`, `name`,
  `version`, `vendor`, `description`, `tier`, `state`, `statusText`, `buildMarker`,
  `removable`) for the Plugins settings page.
- `setPluginEnabled(id, bool)` — persists the setting (keyed by manifest `id`, via
  `PluginSettings`) and activates/deactivates immediately to match. Idempotent.
- `reloadPlugin(id)` — deactivate if active, re-inspect the stored path (`inspect()` for
  a bare dylib, `inspectPackage()` for a package — keyed off `packageDir`), activate
  again if enabled. No directory rescan (unlike the old "reload = rescan everything"
  behavior, since dropped — a stale scan could silently pick up an unrelated file at the
  same path).
- `installPlugin(zipPath)`/`removePlugin(id)` (U3.2) — thin wrappers around
  `PluginInstaller` that also keep `_records` in sync: install re-inspects the freshly
  extracted package and adds/replaces its record, and deletes a package with the same id in
  another folder of the user plugins directory; remove deactivates first, then deletes.
  Both return an empty string on success, a human-readable error otherwise. Picking the
  file in the install dialog counts as the D10 consent (same intent reasoning as D14), so
  install routes the fresh record through `approvePlugin()`.
- `approvePlugin(id)` (U3.3) — the one consent flow: strips quarantine (macOS), records
  the consent digest (manifest version + SHA-256 over the manifest and resolved binary,
  in `PluginSettings`) so approval persists across restarts until the plugin's content
  changes, then activates if enabled. Fails closed: an unreadable plugin stays
  unapproved.

#### `PluginInstaller` — Package Install/Remove ([PluginInstaller.h](PluginInstaller.h))

A static utility backing the Plugins settings page's "Install plugin…"/"Remove" actions
(U3.2, D8):

- `installFromFile(zipPath)` reads and validates `qgcplugin.json` at the archive root
  *before* extracting anything else, then extracts to `<user-plugins-dir>/<manifest.id>/`,
  replacing any existing install of the same id. Extraction is in-process via
  [QGCCompression](../Utilities/Compression/QGCCompression.h) rather than shelling out, so
  the extracted files are never quarantined by Gatekeeper the way a browser download would
  be (01 §1.4) — a per-entry path check rejects zip-slip attempts (`../` escapes) before
  any file is written.
  The package is extracted beside the installed copy and renamed into place, so a failed
  reinstall leaves the installed copy whole. A package that cannot load is refused when it
  would replace an installed one.
- `removePackage(packageDir)` deletes a package directory entirely, but only one directly
  inside `<user-plugins-dir>`. It takes the record's own directory, never a path built from
  a manifest id, which a hand-dropped package can set to `..`. It renames the package into
  `.removing/` before it deletes it, so a failed remove leaves the package whole; the next
  start deletes anything left there. A link is removed, and its target is left alone. The caller
  (`QGCPluginManager::removePlugin`) is responsible for deactivating the plugin first, and
  offers Remove only on the record that owns its id, never on a duplicate.
- `isFileQuarantined(path)`/`stripQuarantine(path)` (macOS only) check/clear
  `com.apple.quarantine` — for plugins that arrived by some other means than
  `installFromFile()` (e.g. dropped into the plugins directory by hand) and still carry
  the attribute. `QGCPluginManager`'s trust gate checks a package's manifest plus its
  resolved binary (D15 — the only files whose quarantine status matters; QML/assets are
  read as data) and gates hits into `PluginState::NeedsApproval`; `approvePlugin(id)`
  strips the whole package tree (or the bare file) before activating.

#### `PluginCatalog` and `PluginCatalogManager` — Plugin Catalog ([PluginCatalogManager.h](PluginCatalogManager.h))

The Browse section of the Plugins settings page installs and updates plugins from a catalog: an
`index.json` file at the address in the `catalogUrl` setting. An empty address turns the catalog
off. The index format is in the
[qgc-plugin-catalog README](https://github.com/jackhurley303/qgc-plugin-catalog#entry-format-schema-v1).

- `PluginCatalog` parses the index (schema version 1). It ignores fields it does not know, and
  drops packages for platform keys this build does not know.
- `PluginCatalogManager` reads the index and offers, for each plugin, the newest version that runs
  on this host. It downloads a package to a temporary folder and checks its SHA-256 and size
  against the index. The package's `qgcplugin.json` must declare the entry's id, version and
  tier. Then `QGCPluginManager::installPlugin()` installs it, or `stagePluginUpdate()` stages it
  for the next start. Only a plugin installed from a package can be updated this way. An update
  of a package in a folder not named after its id is installed at once, not staged.
- An index or package URL must use `https`, or be local. A remote index cannot name a local
  package or image. The index is not trusted, so its one-line text fields lose their line breaks,
  and the QML shows its text as plain text.
- iOS loads no plugin, so there the catalog can be browsed but installs nothing.

#### `QGCPlugin` — Runtime Plugin Base Class ([QGCPlugin.h](../PluginAPI/QGCPlugin.h))

Base class for the loaded plugin instance itself. Code is only for behaviour:
`init(QGCHostServices*)`/`cleanup()` lifecycle and `replayExtension()` (queried only
when the manifest declares `"replay": true`). Everything static — tool menu entry,
panels, the telemetry-logging claim, the display name — is manifest data, never a
virtual.

#### Host Services ([HostServices/](HostServices/))

The host side of the SDK's service seam. `QGCHostServicesImpl` is the id → `QObject`
registry the manager constructs (lazily, on first plugin activation) and passes to every
`QGCPlugin::init()`. Each service is a thin wrapper delegating to the internal owner:

| Service id | SDK interface | Wraps |
| --- | --- | --- |
| `qgc.replay/1` | [QGCReplayService.h](../PluginAPI/QGCReplayService.h) | `LinkManager::startLogReplay()` + the active `LogReplayLink`, `ParameterManager::registerReplayParamFile()`, `Vehicle::registerReplayPlanFile()` |
| `qgc.telemetryLogging/1` | [QGCTelemetryLoggingService.h](../PluginAPI/QGCTelemetryLoggingService.h) | `MAVLinkProtocol`'s tlog recording surface |
| `qgc.vehicles/1` | [QGCVehicleService.h](../PluginAPI/QGCVehicleService.h) | `MultiVehicleManager`: active vehicle, vehicle list, add/remove signals (vehicles handed over as `QObject*`) |
| `qgc.missions/1` | [QGCMissionService.h](../PluginAPI/QGCMissionService.h) | Per-vehicle mission readiness (`Vehicle::initialPlanRequestComplete`) and mission snapshot to a `.plan` file via a transient `PlanMasterController` |
| `qgc.parameters/1` | [QGCParameterService.h](../PluginAPI/QGCParameterService.h) | Per-vehicle parameter readiness (`ParameterManager::parametersReady`) and parameter snapshot to a `.params` file via `ParameterManager::writeParametersToStream` |
| `qgc.parameterDiff/1` | [QGCParameterDiffService.h](../PluginAPI/QGCParameterDiffService.h) | Diffing a QGC- or Mission Planner-format parameter file against a vehicle and writing the accepted differences back, over `ParameterManager` — the same comparison the host's own parameter editor performs, exposed as plain `QVariantMap` entries so a plugin needs no host QML type to load a parameter file |
| `qgc.geotag/1` | [QGCGeoTagService.h](../PluginAPI/QGCGeoTagService.h) | The GeoTag tool's log parsers (`ULogParser`, `DataFlashParser`, `TLogParser`) and `ExifParser`, on one worker thread: camera captures of a flight log, position and time of photos, and a tagged copy of a photo |
| `qgc.logViewer/1` | [QGCLogViewerService.h](../PluginAPI/QGCLogViewerService.h) | One pop-out window of the Log Viewer page (`createWindowedAnalyzePage()` in `MainWindow.qml`): open a log, move the chart cursor, bring the window to the front. The end of the session also ends the replay link of a `.tlog` that the service opened. Not registered on mobile, which has no Log Viewer |
| `qgc.app/1` | [QGCAppService.h](../PluginAPI/QGCAppService.h) | `QCoreApplication` identity (name/org/version) and `AppSettings` storage paths |

Plugins acquire a service with `host->service(id)` and `qobject_cast` to the SDK
interface; an unknown id returns `nullptr` (plugins must tolerate absent services).
Service ids are append-only: a breaking change ships as a new id (`qgc.replay/2`),
never as a change to an existing interface.

#### `QGCPluginInterface` — Qt Plugin Factory Interface ([QGCPluginInterface.h](../PluginAPI/QGCPluginInterface.h))

```cpp
#define QGCPluginInterface_iid "org.qgroundcontrol.QGCPluginAPI/2.0"
inline constexpr int QGCPluginApiVersion = 2;
```

`pluginInterfaceVersion()` is a belt-and-braces runtime check; the manifest's
`apiVersion` (checked during `inspect()`, before any code runs) is authoritative.

## The QML Contract — `QGroundControl.PluginUI`

The second published surface. Where the C++ services say what a plugin may *call*, this
says what its QML may be *built from*.

A plugin's QML has no compile step: it ships in the plugin's own resources and every
`import` resolves at runtime, inside the host's `QQmlEngine`. So the module is a
**resolution contract, not a code library** — it exists so plugin QML can be checked
against a named, curated vocabulary at lint time, while the host keeps supplying every
implementation at runtime. Nothing is vendored, nothing is reimplemented, and a
contributed panel cannot drift from the host's look or theming.

### One roster, two forms

[PluginUI/qmldir](PluginUI/qmldir) is the whole declaration, and the only hand-maintained
list. It ships verbatim as a resource at `:/qml/QGroundControl/PluginUI/qmldir`, which the
engine finds because `QGCCorePlugin::createQmlApplicationEngine()` already puts
`qrc:/qml` on the import path.

Its entries use **explicit relative paths** into the owning module's resource directory
(`QGCLabel 1.0 ../Controls/QGCLabel.qml`). That is load-bearing, not cosmetic:

- `QQmlTypeLoader` keys composite types by URL, so pointing both URIs at one URL yields
  **one type and one singleton instance**. Registering copies of the same `.qml` under a
  second URI instead — the obvious approach, a second `qt_add_qml_module` over the same
  sources — produces two distinct types and two singleton instances that still render
  identically. `test/PluginSystem/PluginUIModuleTest.cc` asserts against that, because
  appearance cannot catch it.
- A `prefer` line achieves the same shared URL but resolves *any* `.qml` sitting in the
  preferred directory, which defeats curation. So does a qmldir `import` directive, which
  re-exports a whole module.

C++ types cannot be declared in a qmldir, so the few the module publishes are
re-registered under the second URI by [PluginUIModule.cc](PluginUIModule.cc). That
registration is additive and yields the *same* C++ type under both URIs — no class moves
out of the executable to be published.

For a package, `tools/derive_plugin_ui_sdk.py` reduces the same roster to the flat form an
out-of-tree consumer needs: a qmldir with bare filenames, copies of the control bodies
(Qt generates no metadata for composite types, so the bodies themselves are the lint
fixture), and a `.qmltypes` carved out of the host build's own generated metadata with its
exports retargeted. `find_package(QGCPluginAPI)` exposes the result as
`QGCPluginAPI_QML_IMPORT_PATH`.

### Two stability tiers

Both tiers are published metadata and resolve identically; they differ in what a consumer
may rely on. The **frozen tier** — the controls, the singletons and most C++ types — accepts
additions freely, but a removal or a shape change is a breaking change needing a version
bump. The **unstable tier** — the map and mission visuals, `PlanMasterController` and the
GeoMap C++ types — is published so plugin QML
resolves at lint time, and is explicitly exempt from the freeze: freezing a core
controller's QML surface is not a commitment the host can credibly keep. The roster marks
which is which.

Engine-level services need no publishing. The `coloredsvg` image provider that
`QGCColoredImage` routes through is registered on the host engine, which the plugin's QML
is already running in.

### The contract watchdog

There is no vtable on this surface, so a removed or changed frozen-tier type fails silently
at panel-load time in someone else's build. CI looks for that:
`tools/check_plugin_ui_contract.py` diffs the freshly derived module (the same `qmldir` and
`.qmltypes` `derive_plugin_ui_sdk.py` produces above) against a committed
snapshot at [`test/PluginSystem/golden/`](../../test/PluginSystem/golden/), per tier — a
frozen-tier removal or shape change fails the build; an addition passes; any change on the
unstable tier is printed but never fails. Both artifacts are compared because Qt generates
no `.qmltypes` metadata for composite types at all, so the `.qmltypes` diff alone cannot see
the control roster, and the qmldir diff alone cannot see a C++ type's property/signal/method
shape. For a `.qml` control the check compares only the roster line: file name, version and
singleton flag. It does not see a property renamed inside the control, so review that by hand.
A deliberate, version-bumped frozen-tier break updates the snapshot with
`--update` rather than editing it by hand.

### The host-global facade

`QGroundControlQmlGlobal` — the app's god object, exposed to base QML as the `QGroundControl`
singleton under URI `QGC` — is itself **not** published, and neither is the `import QGC`
re-export that would drag along `ParameterEditorController` and every other app-level type.
Instead [PluginUIGlobal.h](PluginUIGlobal.h) publishes `QGCPluginUIGlobal`, a narrow facade
carrying only the members that are contract: `multiVehicleManager`, `corePlugin`,
`settingsManager`, `pluginManager`, `globalPalette`, `zOrderTopMost`, `flightMapPosition`,
`flightMapZoom`, `showMessageDialog`, `copyToClipboard`.

It is registered under `QGroundControl.PluginUI` as `QGCPluginUIGlobal` — its own class
name, not the host singleton's QML name (`QGroundControl`). That is a consequence of how
the SDK derivation works, not a stylistic choice: `tools/derive_plugin_ui_sdk.py` carves
this type's SDK-side metadata from its auto-registration under the executable's own `QGC`
module (needed only to give it an `exports:` line at all — composite-style name aliasing
isn't visible to the carve step), so the display name used in `PluginUIModule.cc` must match
the class name exactly or the derived package would publish a type under a name no plugin
actually imports.

Every member **forwards** to the one real `QGroundControlQmlGlobal` singleton instance
(located via `QQmlEngine::singletonInstance()`, the same mechanism `QGCFileDialogController`'s
delegate lambda in [PluginUIModule.cc](PluginUIModule.cc) uses) rather than holding a second
copy of its state — a write through either URI is visible through the other, asserted by
`PluginUIModuleTest::_facadeDelegatesToHostGlobal_test`.

## Plugin Lifecycle

```text
1. Application Startup (before the QML engine exists — QGCApplication.cc)
   └── QGCPluginManager::init()
       └── QGCPluginManager::_loadPlugins()
           ├── PluginInstaller::applyPendingUpdates() — runs before the scan, because a
           │   mapped binary cannot be replaced. Moves each update staged in
           │   <user-plugins-dir>/.pending/<id>/ into place, holding the old package in
           │   .previous/<id>/ until the move succeeds. The scan never finds either.
           ├── QGCPluginLoader::defaultPluginPaths()
           ├── QGCPluginLoader::inspectDirectories() — reads manifests + contributions,
           │   zero code run
           └── _processInspected():
               ├── Registers each valid plugin's id with PluginSettings
               ├── Duplicate id → Failed, recorded, never activated
               ├── Disabled by settings → recorded as Disabled, _activateRecord()
               │   is never called (its code never runs)
               └── Otherwise → _activateRecord():
                   ├── QGCPluginLoader::activate() — instance()/qobject_cast/createPlugin();
                   │   a no-op for tier Qml (no binary — info.plugin stays null)
                   ├── plugin->init(host) iff a plugin instance exists (tier != Qml)
                   ├── replayExtension() queried iff the manifest declares "replay";
                   │   first plugin wins, a second is logged (qCWarning) and ignored
                   ├── Clears the QML component cache iff an engine exists and the
                   │   plugin contributes QML — the plugin's resources were only
                   │   registered by the dlopen above, and must be visible before
                   │   the contribution signals below reach QML
                   └── Publishes the manifest-derived contributions to QML

2. Runtime
   ├── User toggles a plugin → QGCPluginManager::setPluginEnabled(id, bool)
   │   ├── Enabling: _activateRecord(), exactly as at startup
   │   └── Disabling: _deactivateRecord()
   └── QGCPluginManager::reloadPlugin(id) — deactivate, re-inspect the stored file
       path (no directory rescan), activate again if enabled

3. Application Shutdown
   └── QGCPluginManager::cleanup() — _deactivateRecord() on every Active record,
       then the records are dropped
```

### Teardown is activation, inverted

`_deactivateRecord()` is the **only** teardown in the manager: every path that stops a
running plugin — disable, reload, install-over, remove, shutdown — goes through it, so a
plugin's `cleanup()` always sees the same ordering. It runs `_activateRecord()` backwards:

0. **The record gives up the instance** — `record.plugin` is nulled and the state set
   before anything below emits, so a slot reading the record during those emissions never
   finds a plugin on its way out. The instance stays alive in a local; steps 1 and 2 run
   against a live object.
1. **Drop the host's derived pointers into the plugin** (`_recalcReplayExtension()`,
   `_recalcLoggingController()`). This cannot wait for the caller's epilogue:
   `reloadPlugin()` and `installPlugin()` dlopen and activate a *new* build first, and the
   contribution signals let QML read `replayExtension` in between — a pointer into the
   plugin destroyed in step 3 would still be live across all of it.
2. **Remove the contributions.** The QML side services those signals *synchronously*, so
   that emission is what makes the views let go of the departing panels, and it has to
   happen while the plugin is still alive. (Mirror of activation's constraint, where the
   QML cache must be cleared *before* the same signals are emitted.)
3. **`plugin->cleanup()`, then delete the instance.** The plugin object dies last.

Activation's QML-cache clear has **no inverse here, deliberately**:
`clearComponentCache()` is engine-wide, so a clear per disable would recompile every
component in the app, and nothing needs it — a cached compilation unit instantiates
nothing by itself, and step 2 already retired the panels.

Like `_activateRecord()`, it leaves `_notifyRecordsChanged()` to its caller: the epilogue
runs once per operation, not once per record touched.

**What deactivation does not do is unload the library.** `QGCPluginLoader::activate()`
calls `unload()` only on its failure paths, so a plugin that loaded stays mapped for the
life of the process — and it must, because a plugin whose QML module has been imported
cannot be unloaded at all: QML type registrations are permanent. A deactivated plugin's
types therefore stay resolvable in the engine, and `cleanup()` — see the contract on
[QGCPlugin::cleanup()](../PluginAPI/QGCPlugin.h) — is the only thing standing between a
re-enable and duplicated wiring.

That same mapping is why **replacing a plugin's binary in place cannot take effect until
restart**: `QPluginLoader` keys its instance cache by file path and hands back the image
already mapped, whatever is now on disk. The manager fingerprints each binary when it
first maps it, flags `PluginLoadInfo::staleImage` when a later activation finds the file
changed, and says so in the record's `statusText` — the install succeeded, but the build
the user just installed is not the one executing.

On Android, a package's `.so` loads at run time like any other platform's. The
`android-arm64` key holds an NDK-built binary; the packer and Qt's plugin loader
(`QPluginLoader`) refuse an x86-64 binary. Only the packer refuses a glibc one; if one
gets past it, activation fails at `dlopen`.

## Creating a Plugin

See [plugins/README.md](../../plugins/README.md) for the plugin-author's-eye view
(manifest schema, CMake pattern, search paths, settings behavior). This document is the
architecture reference for the loader/manager internals themselves.

## Examples

See `/plugins/` for complete examples:

- `example/` — minimal plugin with a tool menu item
- `qdrive/` — full-featured plugin with AWS integration
