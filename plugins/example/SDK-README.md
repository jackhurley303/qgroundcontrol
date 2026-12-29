# QGroundControl Plugin SDK

This package lets you build a QGroundControl **Tier B** plugin — a `.dylib`/`.so`/`.dll`
that loads into a QGC build you never compiled, without cloning the QGC source tree.
It contains:

```text
include/QGCPluginAPI/...          # public headers (QGCPlugin, QGCPluginInterface,
                                   # QGCHostServices, and the host service interfaces)
lib/libQGCPluginAPI.*.dylib       # the versioned SDK shared library (macOS)
lib/libQGCPluginAPI.so.*          # the same, on Linux
lib/libQGCPluginAPI_arm64-v8a.so  # the same, on Android
bin/QGCPluginAPI.dll, lib/        # the same on Windows: the DLL and its import library
lib/cmake/QGCPluginAPI/...        # find_package(QGCPluginAPI) config
qml/QGroundControl/PluginUI/...   # the published QML vocabulary (see below)
example/                          # a copy-and-build starting point (see below)
tools/verify_plugin_out_of_tree.py  # the out-of-tree gate (see Try it below)
tools/plugin-verify.schema.json     # its manifest schema
SDK-README.md                     # this file
```

## The QML vocabulary

If your plugin contributes UI, its QML may use the types published by the
`QGroundControl.PluginUI` module in `qml/`. There is nothing to link or deploy: your
plugin's QML runs inside the host's QML engine, so the host supplies every
implementation. The package's copy exists so you can *check* your QML without a QGC
checkout — but don't lint it by hand; use `tools/verify_plugin_out_of_tree.py` (see
*Try it* below), which is the actual local gate and also closes a gap a bare `qmllint`
call cannot:

**A plain `qmllint` run does not isolate you from your own Qt install.** If your machine
happens to have a Qt module installed that the SDK does not guarantee (`Qt5Compat`,
`QtCharts`, ...), an ordinary `qmllint -I "$SDK/qml" MyPanel.qml` resolves it from your
default import path and passes — then fails for the next person whose Qt is leaner, or in
CI. The verifier avoids this by running `qmllint --bare` (no default import directories)
against `$SDK/qml` plus a **staged, tool-published allowlist** of the Qt QML modules the
SDK actually guarantees — not by inspecting your Qt install for "guarantee" metadata,
because there is none. The C++ side gets the same treatment: your plugin's declared
`find_package(Qt6 COMPONENTS ...)` is diffed against that same guaranteed set as a static
text check, no second Qt install required. The guaranteed sets are versioned inside the
tool (`GUARANTEED_QT_COMPONENTS`, `GUARANTEED_QML_MODULES` in
`tools/verify_plugin_out_of_tree.py`).

The module has two tiers, marked in its `qmldir`. The frozen tier (controls, `ScreenTools`,
`QGCPalette`) gains types but never loses or reshapes one without a major version bump.
The map and mission types are published for lint-time resolvability only and are
explicitly exempt from that freeze — use them knowing they can change. Anything not in the
`qmldir` is not part of the contract, even if it exists in a QGC build you happen to have.

## Lifecycle: `init()` and `cleanup()` must be inverses

The user can disable and re-enable your plugin from the Plugins settings page **without
restarting QGroundControl**, so `init(host)`/`cleanup()` run once per activation each, in
strict alternation, for as long as the app is up. The next `init()` receives the *same*
`QGCHostServices` object as the first — so anything `cleanup()` leaves connected is not a
one-off leak, it is a second copy of your wiring, and the cycle after that a third.

The contract, in the form a test can assert it (the full text lives on
`QGCPlugin::cleanup()` in `include/QGCPluginAPI/QGCPlugin.h`):

> No `QObject` your plugin created between `init()` and `cleanup()` outlives `cleanup()`,
> and the host services object's connection count returns to what it was before `init()`.

Two details that decide whether you actually meet it:

- **Created, not merely owned.** A parentless `QTimer` holding a lambda that captures
  `this` runs your code exactly as a member would. The objects that get missed are the ones
  outside your object tree, which is why `ExamplePlugin.cc` deliberately uses one as its
  demonstration and destroys it explicitly.
- **The host counts before it destroys you.** Teardown is `cleanup()` *then* `delete`, so a
  connection you leave for your destructor to drop is still there when the count is taken.
  Disconnect from every host object explicitly.

Two things survive a cycle by construction and are not yours to undo: the **library image**,
which is never unmapped, and your **QML type registrations**, which are permanent — a
disabled plugin's types stay resolvable in the engine. The consequence is that your QML
singletons must stay **C++-owned** (parented, with `create()` returning that instance) so
`cleanup()` can destroy them; an engine-owned singleton sits outside any teardown you can
write.

The host withdraws your contributions before calling `cleanup()`, which retires the panels
the standard views built from them. A panel the user has **popped out** into its own window
closes too. QML objects can be destroyed a little later than that, so `cleanup()` must still
tolerate one being alive and bound to you.

`plugins/example/ExamplePlugin.cc` is the reference implementation, and QGC's own
`PluginTeardownTest` drives this exact cycle against the built example — activate, `init()`,
`cleanup()`, activate again — and fails if the connection count does not come back. Note what
that does *not* check: an object you leak without a host connection is invisible to it. The
count is the part the host can measure for you; the objects are yours to account for.

## Compatibility contract

> A plugin built against SDK major N runs on any host with SDK major N and
> hostVersion in the declared range, on the same platform, same Qt major series
> (host Qt ≥ plugin's build Qt, per Qt's forward binary-compatibility guarantee),
> same compiler ABI (MSVC / libc++ / libstdc++).

Concretely, for this package:

- **SDK major:** `find_package(QGCPluginAPI 2 REQUIRED)` — reject anything else at
  configure time rather than discover an ABI mismatch at runtime.
- **`hostVersion`** in your manifest declares the QGC app-version range your plugin
  supports (`{"min": "5.0", "max": ""}` = "5.0 and later"). The host checks this before
  ever instantiating your plugin.
- **Platform + Qt kit:** build against the Qt this SDK was built with. The SDK's
  `find_package(QGCPluginAPI)` sets `QGCPluginAPI_QT_VERSION` (the full Qt version) and
  `QGCPluginAPI_PLATFORM_KEY` (the `bin/<key>/` folder your package uses). A host running a
  different Qt major, or an older minor than your plugin's build Qt, refuses the plugin
  before you consent to it. A host running the same or a newer minor works.
- **Linux glibc floor:** build the plugin on the OS image that builds QGC's AppImage,
  currently Ubuntu 24.04 (glibc 2.39). A plugin built against a newer glibc than the host's
  fails to load.
- **Package keys:** `macos-universal`, `windows-x64`, `linux-x64` and `linux-arm64` have an
  SDK package. `android-arm64` is a package key too. Its SDK comes from
  `cmake --install <build> --component QGCPluginSDK --prefix <sdk-dir>` on an Android build of
  QGroundControl.
  `windows-arm64` and `android-x64` are loader keys only.
- **Compiler ABI (macOS):** build with the same Xcode/Clang toolchain family QGC itself
  ships with (libc++). Mixed Debug/Release configs are accepted looseness — not
  guaranteed, but libc++ makes it mostly work in practice.
- **Compiler ABI (Linux):** build with GCC and libstdc++, as the Qt `gcc_64` kit does.
- **Compiler ABI (Windows):** pin the **same MSVC toolset family and CRT** as the SDK was
  built with. Mixing them is unsupported. Build Release: a Debug plugin loads a second Qt
  and CRT beside the host's.

## ABI rules (why the contract holds)

The SDK's classes are frozen by convention, not by the compiler, so plugin authors and
QGC maintainers share one discipline:

- **d-pointers, no exported data members.** Every SDK class hides its state behind an
  opaque pointer; adding a field never shifts a plugin-visible layout.
- **Append-only evolution.** A shipped virtual is never added, removed, or reordered.
  New capability ships as a new host service id (e.g. `qgc.replay/2`), never as a change
  to an existing interface — see the service table in the QGC source's
  `plugins/README.md`.
- **`apiVersion` is the escape hatch, not the norm.** It only bumps on a genuine break
  (a new SDK major), and every plugin rebuilds against the new major in lockstep — there
  is no in-place "minor ABI break."
- **`apiVersion` is tier-scoped.** It gates the *C++* ABI, so it's required and checked
  exactly for `tier: "sdk"` and `tier: "internal"` manifests. A `tier: "qml"` package (no
  compiled binary at all) doesn't touch the C++ ABI and isn't gated by it — see
  `qmlApiVersion` in the QGC source's `plugins/README.md`.
- **Cross-boundary payloads prefer `QVariantMap`/`QJsonObject`/`QString`** over new
  value types, matching the manifest/contribution style throughout the loader.

## Try it

The example already contributes a real fly-view and plan-view panel plus a tool-menu
page, and a pin on the Fly View map (`ExampleFlyViewPanel.qml`, `ExamplePlanViewPanel.qml`,
`ExamplePluginView.qml`, `ExampleFlyViewMapItem.qml`,
and their dock/toolbar counterparts, bundled via `ExamplePlugin.qrc`) built entirely
against the `QGroundControl.PluginUI` module documented above. `tools/verify_plugin_out_of_tree.py`
(installed alongside its schema at `<sdk>/tools/`) is the one command that builds it
standalone, runs its test/forbidden-symbol/QML axes (each claimed or declared N/A in
`plugin-verify.json`), and lints its QML with the isolation described above — run it
from the unpacked SDK root:

```bash
python3 tools/verify_plugin_out_of_tree.py example --sdk "$(pwd)" --qt-root <your Qt prefix>
```

Leave `--qt-root` off (or set `QT_ROOT`) and the tool picks the newest desktop Qt kit for your
machine under `~/Qt`, or `C:\Qt` on Windows. It stops and asks for `--qt-root` when it finds
no desktop kit, or when two desktop kits share the newest Qt version (for example two MSVC years).

On Windows, run the tool from the same `vcvars64` shell you build in: the build needs `cl`, and
the build-marker check reads the library's exports with `dumpbin`. A shell without `dumpbin`
stops the tool before it builds. The tool reports the forbidden-symbol check as N/A on Windows,
even when the manifest enables it, because MSVC resolves every import at link time and an undefined symbol already fails the link.

For an Android SDK, the same tool cross-builds. Pass the Android kit as `--qt-root`. Pass the
host's desktop kit of the same Qt version as `--host-qt-root`. Without it, the tool uses the
desktop kit beside the Android one. Set `ANDROID_NDK_ROOT` to the NDK folder. This command is for
an x86_64 Linux host. On arm64 Linux use `gcc_arm64`; on macOS use `<Qt>/<version>/macos`.

```bash
ANDROID_NDK_ROOT=<ndk> python3 tools/verify_plugin_out_of_tree.py example --sdk "$(pwd)" \
  --qt-root <Qt>/<version>/android_arm64_v8a --host-qt-root <Qt>/<version>/gcc_64
```

The tool reports the test axis as N/A, because the tests are Android binaries the host cannot
run. It reads symbols with the NDK's `llvm-nm`. An ELF check confirms the library's machine,
its Android mark and 16 KB page alignment. A missing NDK, `llvm-nm` or host kit stops the tool.

Your `CMakeLists.txt` should also call `qgc_plugin_build_marker()` (see
`example/CMakeLists.txt`) and add the source it returns to your plugin target. It bakes a
per-build value into an exported symbol that QGC reads back **from the loaded image**, so
the Plugins settings page can show which build of your plugin is actually running — the
file on disk cannot answer that, because replacing a plugin while QGC is running leaves
the old image mapped and executing. The function comes from the SDK itself
(`find_package(QGCPluginAPI)` provides it); the verifier fails a plugin that doesn't call
it.

Every plugin the tool verifies needs a `plugin-verify.json` manifest beside its
`CMakeLists.txt` (see `example/plugin-verify.json`) — an unknown key, a missing axis, or
an axis that resolves to zero work is an error, never a silent pass. Add `--deploy` to
copy the built artifact into QGC's per-user plugins directory on success, or build and
copy it manually:

```bash
cmake -B build -S example -DCMAKE_PREFIX_PATH=$(pwd)
cmake --build build
```

(`CMAKE_PREFIX_PATH` points `find_package(QGCPluginAPI)` at this unpacked SDK — set it
to wherever you extracted the zip.)

On Windows, open the **x64 Native Tools Command Prompt for VS** (or run `vcvars64.bat` in
cmd first). Build with the MSVC toolset family that built the SDK, in the **Release**
configuration. Put the Qt prefix for that toolset on `CMAKE_PREFIX_PATH` beside the SDK,
separated by `;`:

```bat
cmake -G Ninja -B build -S example -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_PREFIX_PATH="<sdk>;<Qt>\<version>\msvc2022_64"
cmake --build build
```

A Release QGC refuses a Debug build when you install it, before you consent: a Debug plugin
would load a second Qt and CRT beside the host's.

The build copies the library into QGC's per-user plugins directory for you (the example's
CMake does this); the table shows where. Relaunch QGC to load it. To copy it yourself, take
it from `build`. Delete the auto-deployed copy before you test an installed `.qgcplugin`
package (the zip `tools/pack_plugin.py` makes), or the copy loads in its place.

| Platform | Plugins directory |
| --- | --- |
| macOS | `~/Library/Application Support/QGroundControl/QGroundControl/plugins/` |
| Linux | `~/.local/share/QGroundControl/QGroundControl/plugins/` |
| Windows | `%APPDATA%/QGroundControl/QGroundControl/plugins/` |

(The first folder is the organization, the second the application. A daily build uses
`QGroundControl Daily` as the application folder.)

A newly-discovered plugin in this directory needs to be enabled once from
Application Settings → Plugins before it runs. If it doesn't appear or shows
"Incompatible"/"Failed to load", check the reason shown there — it's the manifest gate
(`hostVersion`, `apiVersion`, or a Qt/library-load error) telling you exactly why,
without having run any of your code.

## macOS signing note

Locally built plugins are automatically ad-hoc signed by the linker and load
into unsigned dev builds of QGC with no extra steps. Loading into a **notarized
release** build of QGC additionally requires the host to carry the
`disable-library-validation` entitlement (see the QGC source's macOS implementation
plan, §1.3/§1.4) — that's a QGC-side release-signing concern, not something a plugin
author configures. If you distribute your plugin outside this installer path, sign it
with a Developer ID certificate (and notarize it) so Gatekeeper doesn't quarantine it
for your users.

## Platform notes

- **Windows** has no soname mechanism — a DLL's filename doesn't carry the SDK major the
  way `libQGCPluginAPI.2.dylib` does on macOS. Rely on the manifest's
  `apiVersion` gate (which rejects before any of your code runs) rather than assuming the
  DLL filename tells you anything.
- **Android** loads a native plugin from the `android-arm64` key. See *Building for
  Android* below.

## Building for Android

An Android build of QGroundControl produces the Android SDK with
`cmake --install <build> --component QGCPluginSDK --prefix <sdk-dir>`. The folder
`<sdk-dir>` is the SDK root that the rest of this section runs from. The SDK's
`QGCPluginAPI_PLATFORM_KEY` is `android-arm64`. Build a plugin against it by cross-building from a Linux host. Linux is the
host that was tested. You need:

- **Qt's Android kit** for `arm64-v8a`, at the same Qt version as the SDK
  (`QGCPluginAPI_QT_VERSION`). The kit ships `lib/cmake/Qt6/qt.toolchain.cmake`.
- **The host Qt** for the same version (`gcc_64` on Linux). Pass its prefix as
  `QT_HOST_PATH`. The build runs the host's `moc`, `rcc` and other tools.
- **The NDK that built QGroundControl.** The SDK records its major version
  (`QGCPluginAPI_ANDROID_NDK_MAJOR`, currently 27). Your plugin needs
  `libc++_shared.so`, and QGroundControl's APK carries the copy built with that NDK. A
  plugin built with another NDK major can fail to load after you install it. `find_package(QGCPluginAPI)` fails the
  configure on a different major. Set `ANDROID_NDK_ROOT` to the NDK folder.
- **A target API of 28 or lower.** The SDK records QGroundControl's own minimum API
  (`QGCPluginAPI_ANDROID_MIN_SDK`, currently 28). A plugin built for a higher API can call a
  libc symbol an older device lacks. It then fails only on that device.
  `find_package(QGCPluginAPI)` fails the configure when `ANDROID_PLATFORM` names a higher API.
  The kit's default is 28.

Run these commands from the unpacked SDK root:

```bash
export ANDROID_NDK_ROOT=<ndk>
cmake -G Ninja -B build -S example -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=<Qt>/<version>/android_arm64_v8a/lib/cmake/Qt6/qt.toolchain.cmake \
  -DQT_HOST_PATH=<Qt>/<version>/gcc_64 \
  -DQT_ANDROID_ABIS=arm64-v8a \
  -DQGCPluginAPI_DIR="$(pwd)/lib/cmake/QGCPluginAPI"
cmake --build build
```

Pass `-DQGCPluginAPI_DIR=` as shown. Under the Android toolchain, `CMAKE_PREFIX_PATH` is
ignored when `find_package` looks for the SDK. The build needs no resource-compression
option, because Qt's own rules turn zstd off for the Android kit. Qt's link flags give the
library 16 KB page alignment. Add nothing for devices with 16 KB pages.

The build writes `qgcplugin.json` into `build`. The packer zips the whole folder it is given.
So copy the file into an empty folder and pack that folder. Run this from the SDK root too:

```bash
mkdir stage && cp build/qgcplugin.json stage/
python3 tools/pack_plugin.py stage --binary build/libExamplePlugin.so --platform android-arm64
```

The package lands in the current folder as `org.qgroundcontrol.example-1.0.0.qgcplugin`.
The packer refuses a library that the NDK did not build. An Android build does not copy the
library into a plugins folder. Install the package on the device through Application
Settings → Plugins → Install plugin…

**Tested on Android 16 only** (API 36), on one tablet. The loader, the install flow and the
plugin build are not tested on other Android versions.
