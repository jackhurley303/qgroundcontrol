/****************************************************************************
 *
 * (c) 2009-2024 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QList>
#include <QtCore/QLoggingCategory>
#include <QtCore/QString>

Q_DECLARE_LOGGING_CATEGORY(PluginInstallerLog)

class PluginManifest;

/// @brief Result of a PluginInstaller operation
struct PluginInstallResult
{
    bool success = false;
    QString errorString;  ///< Reason for failure; empty on success
    QString pluginId;     ///< Manifest id of the installed or updated package
};

/// @brief Installs and removes .qgcplugin packages from the user plugins directory (D8, U3.2)
///
/// A .qgcplugin file is a zip archive with a package directory's contents at its root
/// (qgcplugin.json, optionally bin/<platform>/...). Extraction is done in-process via
/// QGCCompression rather than shelling out to an external unzip tool: files QGC itself
/// writes are not quarantined by Gatekeeper, so the extracted package loads cleanly
/// without a user having to fight com.apple.quarantine on every file (01 §1.4).
class PluginInstaller
{
public:
    PluginInstaller() = delete;

    /// @brief Read and validate a package's qgcplugin.json without extracting anything
    /// Runs every archive check installFromFile() and stageUpdate() run before they
    /// extract: a real zip, no unsafe or bundled-runtime entry, exactly one manifest at
    /// the root, a valid manifest whose id can name a package directory, not tier internal.
    /// @param zipPath Absolute path to the .qgcplugin file
    /// @param errorOut Why the package was rejected; untouched on success
    /// @return The manifest, or one with an empty id on rejection
    static PluginManifest readManifest(const QString& zipPath, QString* errorOut);

    /// @brief Install a .qgcplugin package from a zip file into the user plugins directory
    /// Reads and validates qgcplugin.json at the archive root before extracting anything;
    /// a malformed or missing manifest is rejected without writing to disk. Extracts beside
    /// <user-plugins-dir>/<manifest.id>/, then renames the result into place, replacing any
    /// existing install of the same id. A failed install leaves an existing install whole.
    /// A package that cannot load is refused when it would replace an installed one.
    /// @param zipPath Absolute path to the .qgcplugin file
    /// @param installedIds Ids of every known plugin, bundled ones and renamed folders included
    /// @return Result with the installed plugin's id on success
    static PluginInstallResult installFromFile(const QString& zipPath, const QStringList& installedIds = {});

    /// @brief Remove an installed package directory
    /// Deletes packageDir entirely, and only if it is a package directly inside the user
    /// plugins directory: never a bundle-shipped plugin, the plugins directory itself, or a
    /// staging directory. The path is the package's own, never one built from a manifest id,
    /// which a hand-dropped package can set to anything. The package is renamed out of the
    /// scan before it is deleted, so a failed remove leaves it whole. A link is removed, and
    /// its target is left alone. The caller is responsible for deactivating the plugin first.
    /// @param packageDir Absolute path of the package directory to remove
    static PluginInstallResult removePackage(const QString& packageDir);

    /// @brief Stage an update to an installed package, to be applied at the next start
    /// A loaded plugin's binary stays mapped until the process exits, so an update is
    /// extracted beside the installed package rather than over it. Runs the same archive
    /// checks as installFromFile(), refuses a package whose manifest id is not pluginId,
    /// refuses an id that is not installed, and refuses a package that would not load on
    /// this host. Extracts to pendingUpdateDir(pluginId), replacing any update already
    /// staged for that id.
    /// @param pluginId Manifest id of the installed plugin being updated
    /// @param zipPath Absolute path to the .qgcplugin file
    /// @return Result with pluginId; success only if the update was staged
    static PluginInstallResult stageUpdate(const QString& pluginId, const QString& zipPath);

    /// @brief Move every staged update into place. Call before the first plugin scan.
    /// Per package: the installed package is renamed aside, then the staged one is
    /// renamed into its place. A staged package that would not load, one with no
    /// installed package to replace, or a move that fails, leaves the installed
    /// package as it was. A staged package that cannot be installed is discarded, so it
    /// is refused once. One whose move failed is kept, and the next start tries again.
    /// Also finishes a swap a previous run was killed in the middle of.
    /// @return One result per staged package, keyed by its directory name
    static QList<PluginInstallResult> applyPendingUpdates();

    /// @brief Delete the update staged for pluginId, if any
    /// @return true if nothing is staged for pluginId afterwards
    static bool discardPendingUpdate(const QString& pluginId);

    /// @brief Where stageUpdate() puts the update for pluginId. The plugin scan never
    /// discovers it: the scan only takes direct children of a search directory that
    /// carry qgcplugin.json, and this is one level deeper.
    static QString pendingUpdateDir(const QString& pluginId);

    /// @brief The directory packages are installed into (the user-writable entry of
    /// QGCPluginLoader::defaultPluginPaths())
    static QString userPluginsDir();

#if defined(Q_OS_MACOS)
    /// @brief True if filePath carries the com.apple.quarantine extended attribute
    /// (set by the OS when a file arrives via a quarantine-aware app, e.g. a browser
    /// download unzipped by Finder). Files extracted in-process by installFromFile()
    /// never carry it; this is for plugins a user drops into the plugins directory by
    /// hand (01 §1.4). The startup gate checks a package's manifest plus its resolved
    /// binary — the only files whose quarantine status matters (D15); QML/assets are
    /// read as data and never Gatekeeper-gated.
    /// @param filePath Absolute path to a single file
    static bool isFileQuarantined(const QString& filePath);

    /// @brief Strip the com.apple.quarantine attribute from path — every file under it
    /// when it is a directory (a package), or the file itself (a bare dev-loop dylib).
    /// Consent-gated: call only after explicit user approval to run a downloaded plugin.
    /// @param path Absolute path to a package directory or a plugin file
    /// @return true if the attribute was removed (or was never present) everywhere
    static bool stripQuarantine(const QString& path);
#endif
};
