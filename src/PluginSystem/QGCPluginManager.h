/****************************************************************************
 *
 * (c) 2009-2024 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QHash>
#include <QtCore/QLoggingCategory>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QVariantList>
#include <QtQmlIntegration/QtQmlIntegration>

#include "PluginRecordStore.h"
#include "QGCPluginLoader.h"
#include "QGCReplayExtension.h"

Q_DECLARE_LOGGING_CATEGORY(QGCPluginManagerLog)

class QGCHostServicesImpl;
class QQmlEngine;

/**
 * @class QGCPluginManager
 * @brief Manages runtime-loaded QGroundControl plugins
 *
 * This singleton owns one record per discovered plugin — in any state — and the
 * policy decisions around them: which plugins are enabled (settings keyed by
 * manifest id), which get activated, and what contributions they expose to QML.
 * Disabled and incompatible plugins are recorded from their manifest alone;
 * their code never executes.
 */
class QGCPluginManager : public QObject
{
    Q_OBJECT
    QML_UNCREATABLE("")
    // clang-format off
    Q_PROPERTY(QVariantList        loadedPlugins      READ loadedPlugins      NOTIFY loadedPluginsChanged)
    Q_PROPERTY(QVariantList        knownPlugins       READ knownPlugins       NOTIFY loadedPluginsChanged)
    Q_PROPERTY(QVariantList        toolMenuItems      READ toolMenuItems      NOTIFY toolMenuItemsChanged)
    Q_PROPERTY(QGCReplayExtension* replayExtension    READ replayExtension    NOTIFY replayExtensionChanged)
    Q_PROPERTY(QVariantList        flyViewPanelItems  READ flyViewPanelItems  NOTIFY flyViewPanelItemsChanged)
    Q_PROPERTY(QVariantList        flyViewMapItems    READ flyViewMapItems    NOTIFY flyViewMapItemsChanged)
    Q_PROPERTY(QVariantList        planViewPanelItems READ planViewPanelItems NOTIFY planViewPanelItemsChanged)
    // clang-format on

public:
    explicit QGCPluginManager(QObject* parent = nullptr);
    ~QGCPluginManager() override;

    static QGCPluginManager* instance();
    static void registerQmlTypes();

    /// Initialize the plugin manager and load plugins
    void init();

    /// Hand over the application's QML engine, once it exists, or nullptr when it
    /// goes away. A plugin activated after the engine has started resolving QML
    /// registers its resources too late for the engine's cached directory listings;
    /// the manager invalidates them at activation. Plugins loaded before the engine
    /// is built need nothing, so this may legitimately never be called (unit tests,
    /// headless runs).
    void setQmlEngine(QQmlEngine* engine);

    /// Tear down every active plugin and drop all records — application shutdown.
    /// Runs the same per-record teardown a user-initiated disable does, so the two
    /// paths leave the same observable state behind.
    void cleanup();

    /// Get the list of loaded plugins (for QML)
    /// @return A list of loaded plugin info as QVariantList
    QVariantList loadedPlugins() const;

    /// Get every discovered plugin, in any state, for QML display (e.g. the Plugins
    /// settings page). Each item is a QVariantMap with keys: id, name, version, vendor,
    /// description, state (raw PluginState name, for UI color-coding), statusText
    /// (human-readable status line), updateError (why a staged update was not applied),
    /// updateStaged (an update waits to be applied at the next start), canStageUpdate (false
    /// for a package whose folder is not named after its id: an update installs at once).
    /// @return A list of known plugin info as QVariantList
    QVariantList knownPlugins() const;

    /// Get the list of tool menu items from all loaded plugins.
    /// Each item is a QVariantMap with keys: pluginId, title, icon, source, toolbarSource
    QVariantList toolMenuItems() const { return _toolMenuItems; }

    /// Get the replay extension provided by any loaded plugin, or nullptr if none.
    QGCReplayExtension* replayExtension() const { return _replayExtension; }

    /// Get the list of fly-view panel items from all loaded plugins.
    /// Each item is a QVariantMap with keys: pluginId, name, panelUrl, dockUrl,
    /// defaultWidth, defaultHeight, defaultXFraction, defaultYFraction
    QVariantList flyViewPanelItems() const { return _flyViewPanelItems; }

    /// Get the list of fly-view map items from all loaded plugins.
    /// Each item is a QVariantMap with keys: pluginId, source
    QVariantList flyViewMapItems() const { return _flyViewMapItems; }

    /// Get the list of plan-view panel items from all loaded plugins.
    /// Each item is a QVariantMap with the same keys as flyViewPanelItems()
    QVariantList planViewPanelItems() const { return _planViewPanelItems; }

    /// Returns true if any active plugin has claimed exclusive control of
    /// telemetry logging by declaring "telemetryLogging" in its manifest.
    bool hasLoggingController() const { return _hasLoggingController; }

    /// Enable or disable a plugin: persists the setting and activates or
    /// deactivates the plugin to match. Idempotent.
    /// @param pluginId The manifest id of the plugin
    Q_INVOKABLE void setPluginEnabled(const QString& pluginId, bool enabled);

    /// Reload a plugin from its stored path: deactivate if active, re-inspect
    /// the file, and activate again if the plugin is enabled.
    /// @param pluginId The manifest id of the plugin
    Q_INVOKABLE void reloadPlugin(const QString& pluginId);

    /// Install a .qgcplugin package from a zip file and add it as a new record
    /// (PluginInstaller::installFromFile, U3.2). Replaces any existing record with
    /// the same id (deactivating it first), and deletes its package if that sits in another
    /// folder of the user plugins directory. The file-dialog pick counts as the D10
    /// consent, so the fresh record is approved and activated if enabled. A package that
    /// cannot load never replaces an installed one.
    /// @param zipPath Absolute path to the .qgcplugin file
    /// @return Empty string on success, otherwise a human-readable error
    Q_INVOKABLE QString installPlugin(const QString& zipPath);

    /// Stage an update to an installed package (PluginInstaller::stageUpdate). It is
    /// moved into place at the next start, before the plugin scan. The caller's request
    /// to update pluginId is the D10 consent for exactly the staged content: its digest
    /// is recorded now and becomes the approved digest once the move succeeds, so the
    /// updated plugin activates without asking again unless the staged files change.
    /// A package declaring any other id is refused.
    /// @param pluginId Manifest id of the installed plugin the user asked to update
    /// @param zipPath Absolute path to the .qgcplugin file
    /// @return Empty string on success, otherwise a human-readable error
    QString stagePluginUpdate(const QString& pluginId, const QString& zipPath);

    /// Remove an installed package: deactivate it, delete its directory
    /// (PluginInstaller::removePackage), and drop its record. Only the record that owns
    /// pluginId is removable, so a duplicate of the id never removes the original.
    /// @param pluginId The manifest id of the package to remove
    /// @return Empty string on success, otherwise a human-readable error
    Q_INVOKABLE QString removePlugin(const QString& pluginId);

    /// Approve a plugin currently in the NeedsApproval state — the one consent flow
    /// (D10): strips the com.apple.quarantine attribute (macOS), records the consent
    /// digest so approval persists across restarts until the plugin's content changes,
    /// and activates the plugin if enabled.
    /// @param pluginId The manifest id of the plugin
    Q_INVOKABLE void approvePlugin(const QString& pluginId);

signals:
    /// Emitted when the tool menu items list changes
    void toolMenuItemsChanged();

    /// Emitted when the loaded plugins list changes
    void loadedPluginsChanged();

    /// Emitted when the replay extension changes (plugin loaded or unloaded)
    void replayExtensionChanged();

    /// Emitted when the fly-view panel items list changes
    void flyViewPanelItemsChanged();

    /// Emitted when the fly-view map items list changes
    void flyViewMapItemsChanged();

    /// Emitted when the plan-view panel items list changes
    void planViewPanelItemsChanged();

private:
    void _loadPlugins();
    /// _loadPlugins() over explicit paths, so tests can skip the build's own plugins dir.
    void _loadPluginsFrom(const QStringList& pluginPaths);
    /// Moves staged updates into place and settles their consent digests.
    /// @return Plugin id -> why its update was not applied, for each one that failed
    QHash<QString, QString> _applyPendingUpdates();
    /// Deletes any update staged for pluginId together with its staged consent digest.
    void _discardPendingUpdate(const QString& pluginId);
    void _ensureHostServices();
    void _processInspected(const QList<PluginLoadInfo>& infos);
    void _activateRecord(PluginLoadInfo& record);
    /// The one teardown: inverts _activateRecord, dropping the host's derived
    /// pointers, then the contributions, then the plugin instance. Every path that
    /// stops a running plugin — disable, reload, install-over, remove, shutdown —
    /// goes through here. Like _activateRecord it leaves _notifyRecordsChanged()
    /// to its caller.
    void _deactivateRecord(PluginLoadInfo& record);
    void _addContributions(const PluginLoadInfo& record);
    void _removeContributionsForPlugin(const QString& pluginId);
    void _recalcReplayExtension();
    void _recalcLoggingController();
    /// The one mutation epilogue: both recalcs plus the emit, called at every
    /// site that changes _records' active membership.
    void _notifyRecordsChanged();
    void _activateIfEnabled(PluginLoadInfo& record);
    void _invalidateQmlCache(const PluginLoadInfo& record);
    /// Records the binary as mapped in this process on its first activation, and
    /// on any later one reports whether the file has changed since — the image
    /// stays mapped for the process lifetime, so a changed file means the old
    /// build is what is executing.
    bool _mapBinaryAndDetectStaleImage(const QString& filePath);
    QString _statusText(const PluginLoadInfo& record) const;
    /// Where the plugin came from, in the terms that decide what a user can do with
    /// it: an installed package is removable, a dev-loop bare dylib is the build
    /// system's to replace, a bundle-shipped one is neither.
    QString _sourceText(const PluginLoadInfo& record) const;
    /// True for a package installed under the user plugins directory whose record owns its
    /// id. Bundle-shipped plugins, dev-loop bare dylibs and duplicates of an id are not.
    bool _isRemovable(const PluginLoadInfo& record) const;
    /// The build marker rendered for display — its leading timestamp as a local
    /// date/time. Empty when the record has no binary whose build could be named.
    QString _buildText(const PluginLoadInfo& record) const;

    QVariantList _toolMenuItems;                     // List of tool menu items (from plugins)
    QVariantList _flyViewPanelItems;                 // List of fly-view panel items (from plugins)
    QVariantList _flyViewMapItems;                   // List of fly-view map items (from plugins)
    QVariantList _planViewPanelItems;                // List of plan-view panel items (from plugins)
    PluginRecordStore _recordStore;                  // Owns the record collection and all plugin persistence
    QGCHostServicesImpl* _hostServices = nullptr;    // Service registry handed to every plugin's init()
    QGCReplayExtension* _replayExtension = nullptr;  // First replay extension found across active plugins
    QPointer<QQmlEngine> _qmlEngine;                 // Application QML engine, null until it exists (see setQmlEngine)
    bool _hasLoggingController = false;              // True if any active plugin claims telemetry-logging control
    QHash<QString, QString> _mappedBinaries;         // Plugin binary path -> file fingerprint when first mapped

    friend class MavlinkLogTest;
    friend class PluginCatalogManagerTest;
    friend class QGCPluginManagerTest;
};
