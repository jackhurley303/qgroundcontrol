/****************************************************************************
 *
 * (c) 2009-2024 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#include "QGCPluginManager.h"

#include <filesystem>
#include <system_error>

#include <QtCore/QApplicationStatic>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QLocale>
#include <QtCore/QTimeZone>
#include <QtQml/QQmlEngine>
#include <QtQml/qqml.h>

#include "Fact.h"
#include "HostServices/QGCAppServiceImpl.h"
#include "HostServices/QGCGeoTagServiceImpl.h"
#include "HostServices/QGCHostServicesImpl.h"
#include "HostServices/QGCLogViewerServiceImpl.h"
#include "HostServices/QGCMissionServiceImpl.h"
#include "HostServices/QGCParameterDiffServiceImpl.h"
#include "HostServices/QGCParameterServiceImpl.h"
#include "HostServices/QGCReplayServiceImpl.h"
#include "HostServices/QGCTelemetryLoggingServiceImpl.h"
#include "HostServices/QGCVehicleServiceImpl.h"
#include "PluginInstaller.h"
#include "PluginTrustGate.h"
#include "QGCLoggingCategory.h"
#include "QGCPlugin.h"

QGC_LOGGING_CATEGORY(QGCPluginManagerLog, "PluginSystem.QGCPluginManager");

namespace {

QString pluginStateName(PluginState state)
{
    switch (state) {
    case PluginState::Discovered:
        return QStringLiteral("Discovered");
    case PluginState::Incompatible:
        return QStringLiteral("Incompatible");
    case PluginState::Disabled:
        return QStringLiteral("Disabled");
    case PluginState::Active:
        return QStringLiteral("Active");
    case PluginState::Failed:
        return QStringLiteral("Failed");
    case PluginState::Quarantined:
        return QStringLiteral("Quarantined");
    case PluginState::NeedsApproval:
        return QStringLiteral("NeedsApproval");
    }
    return QStringLiteral("Failed");
}

// Asks the file system, because two spellings can name one directory where case does not matter
bool isSameDirectory(const QString& dir, const QString& otherDir)
{
    std::error_code error;
    return std::filesystem::equivalent(QFileInfo(dir).filesystemFilePath(), QFileInfo(otherDir).filesystemFilePath(), error);
}

}  // namespace

Q_APPLICATION_STATIC(QGCPluginManager, _qgcPluginManagerInstance);

QGCPluginManager::QGCPluginManager(QObject* parent)
    : QObject(parent)
{
    qCDebug(QGCPluginManagerLog) << this;
}

QGCPluginManager::~QGCPluginManager()
{
    qCDebug(QGCPluginManagerLog) << this;
    cleanup();
}

QGCPluginManager* QGCPluginManager::instance()
{
    return _qgcPluginManagerInstance();
}

void QGCPluginManager::registerQmlTypes()
{
    qmlRegisterUncreatableType<QGCPluginManager>("QGroundControl", 1, 0, "QGCPluginManager", "Reference only");
}

void QGCPluginManager::init()
{
    _loadPlugins();
}

void QGCPluginManager::setQmlEngine(QQmlEngine* engine)
{
    _qmlEngine = engine;
}

void QGCPluginManager::cleanup()
{
    // Shutdown is a deactivation of every running plugin, not a second kind of
    // teardown: one shape means a plugin's cleanup() sees the same ordering here
    // as it does when the user flips the toggle.
    // `|| record.plugin` keeps the guarantee the hand-rolled loop had: clear() drops
    // the records without looking at their instances, so a plugin that somehow holds
    // one while not Active would leak, never having been given its cleanup().
    for (PluginLoadInfo& record : _recordStore.records()) {
        if ((record.state == PluginState::Active) || record.plugin) {
            _deactivateRecord(record);
        }
    }
    _recordStore.clear();
    _notifyRecordsChanged();
}

void QGCPluginManager::_recalcLoggingController()
{
    bool found = false;
    for (const PluginLoadInfo& record : _recordStore.records()) {
        if (record.state == PluginState::Active && record.contributions.controlsTelemetryLogging) {
            found = true;
            break;
        }
    }
    _hasLoggingController = found;
}

void QGCPluginManager::_recalcReplayExtension()
{
    QGCReplayExtension* newExt = nullptr;
    for (const PluginLoadInfo& record : _recordStore.records()) {
        if (record.plugin && record.contributions.providesReplayExtension) {
            newExt = record.plugin->replayExtension();
            if (newExt) {
                break;
            }
        }
    }
    if (_replayExtension != newExt) {
        _replayExtension = newExt;
        emit replayExtensionChanged();
    }
}

void QGCPluginManager::_notifyRecordsChanged()
{
    _recalcReplayExtension();
    _recalcLoggingController();
    emit loadedPluginsChanged();
}

QVariantList QGCPluginManager::loadedPlugins() const
{
    QVariantList pluginList;
    for (const PluginLoadInfo& record : _recordStore.records()) {
        if (record.state == PluginState::Active) {
            QVariantMap pluginInfo;
            pluginInfo["name"] = record.manifest.name;
            pluginList.append(pluginInfo);
        }
    }
    return pluginList;
}

QVariantList QGCPluginManager::knownPlugins() const
{
    QVariantList pluginList;
    for (const PluginLoadInfo& record : _recordStore.records()) {
        const QString statusText = record.updateError.isEmpty() ? _statusText(record) : tr("%1 (update failed: %2)").arg(_statusText(record), record.updateError);
        QVariantMap info;
        info["id"] = record.manifest.id;
        info["name"] = record.manifest.name;
        info["version"] = record.manifest.version.toString();
        info["vendor"] = record.manifest.vendor;
        info["description"] = record.manifest.description;
        info["tier"] = PluginManifest::tierToString(record.manifest.tier);
        info["state"] = pluginStateName(record.state);
        info["statusText"] = statusText;
        info["updateError"] = record.updateError;
        const QString pendingDir = PluginInstaller::pendingUpdateDir(record.manifest.id);
        info["updateStaged"] = !pendingDir.isEmpty() && QFileInfo::exists(pendingDir);
        // An update is staged for the folder named after the id, so a package elsewhere has none
        info["canStageUpdate"] = isSameDirectory(record.packageDir, QDir(PluginInstaller::userPluginsDir()).filePath(record.manifest.id));
        info["sourceText"] = _sourceText(record);
        info["buildText"] = _buildText(record);
        // The raw discriminator stays available for the tooltip: two builds are told
        // apart by the whole marker, not by the minute _buildText() renders.
        info["buildMarker"] = record.buildMarker;
        info["removable"] = _isRemovable(record);
        pluginList.append(info);
    }
    return pluginList;
}

QString QGCPluginManager::_statusText(const PluginLoadInfo& record) const
{
    switch (record.state) {
    case PluginState::Active:
        // The plugin runs either way, so this is a status line and not an error:
        // what the user needs to know is that the build they just installed is not
        // the one executing.
        if (!record.staleImage) {
            return tr("Active");
        }
#ifdef Q_OS_ANDROID
        // Home and Back leave the process running; only these end it
        return tr("Active (close QGroundControl from its menu, or swipe it out of Recents, to run the updated build)");
#else
        return tr("Active (restart to run the updated build)");
#endif
    case PluginState::Disabled:
        return tr("Disabled");
    case PluginState::Incompatible:
        return tr("Incompatible: %1").arg(record.errorString);
    case PluginState::Failed:
        return tr("Failed to load: %1").arg(record.errorString);
    case PluginState::Quarantined:
        return tr("Quarantined: %1").arg(record.errorString);
    case PluginState::NeedsApproval:
        // The trust gate records why (new / changed / downloaded), already user-facing
        return record.errorString.isEmpty() ? tr("Approval needed to run") : record.errorString;
    case PluginState::Discovered:
        return tr("Pending");
    }
    return tr("Unknown");
}

QString QGCPluginManager::_sourceText(const PluginLoadInfo& record) const
{
    if (!PluginTrustGate::isUserDirPlugin(record)) {
        // Everything outside the user plugins directory ships with the application:
        // the macOS bundle's PlugIns, the Linux/Windows install's plugins folder.
        return tr("Bundled");
    }
    return record.packageDir.isEmpty() ? tr("Development build") : tr("Installed");
}

bool QGCPluginManager::_isRemovable(const PluginLoadInfo& record) const
{
    if (record.manifest.id.isEmpty() || record.packageDir.isEmpty() || !PluginTrustGate::isUserDirPlugin(record)) {
        return false;
    }
    // removePlugin() acts on the first record with the id, as _processInspected() keeps
    // that one and marks later ones as duplicates.
    for (const PluginLoadInfo& other : _recordStore.records()) {
        if (other.manifest.id == record.manifest.id) {
            return other.packageDir == record.packageDir;
        }
    }
    return false;
}

QString QGCPluginManager::_buildText(const PluginLoadInfo& record) const
{
    // The marker is only ever read off a mapped image (QGCPluginLoader::activate),
    // so a plugin that never activated has no marker for reasons that say nothing
    // about how it was built — and a qml-tier package has no binary to carry one.
    // Neither should be reported as an unknown build.
    if (record.state != PluginState::Active || record.manifest.tier == PluginManifest::Tier::Qml) {
        return QString();
    }

    // A plugin built without qgc_plugin_build_marker() exports no symbol at all. It
    // runs fine, so this is not an error — but it must be visible rather than absent,
    // because a missing line reads as "no build information exists" when what it
    // means is "this plugin cannot tell you which build is running".
    if (record.buildMarker.isEmpty()) {
        return tr("Build unknown");
    }

    // Format is <yyyyMMddHHmmss>-<random>; the random tail exists to keep two builds
    // within one second distinguishable and carries nothing a reader wants.
    const QDateTime built = QDateTime::fromString(record.buildMarker.left(14), QStringLiteral("yyyyMMddHHmmss"));
    if (!built.isValid()) {
        return tr("Build: %1").arg(record.buildMarker);
    }
    return tr("Built %1").arg(QLocale().toString(built, QLocale::ShortFormat));
}

void QGCPluginManager::_activateIfEnabled(PluginLoadInfo& record)
{
    if (_recordStore.isPluginEnabled(record.manifest.id)) {
        _activateRecord(record);
    } else {
        record.state = PluginState::Disabled;
    }
}

void QGCPluginManager::_loadPlugins()
{
    _loadPluginsFrom(QGCPluginLoader::defaultPluginPaths());
}

void QGCPluginManager::_loadPluginsFrom(const QStringList& pluginPaths)
{
    qCDebug(QGCPluginManagerLog) << "=== Plugin Loading Start ===";

    _recordStore.checkCrashSentinel();

    // Before the scan: once a plugin's binary is mapped it stays mapped, so this is
    // the only point in a run where a staged update can still take effect.
    const QHash<QString, QString> updateErrors = _applyPendingUpdates();

    qCDebug(QGCPluginManagerLog) << "Plugin search paths:" << pluginPaths;

    QList<PluginLoadInfo> inspected = QGCPluginLoader::inspectDirectories(pluginPaths);
    for (PluginLoadInfo& info : inspected) {
        info.updateError = updateErrors.value(info.manifest.id);
    }
    _processInspected(inspected);

    qCDebug(QGCPluginManagerLog) << "=== Plugin Loading Complete:" << loadedPlugins().size() << "plugin(s) active ===";
}

QHash<QString, QString> QGCPluginManager::_applyPendingUpdates()
{
    QHash<QString, QString> updateErrors;
    const QList<PluginInstallResult> results = PluginInstaller::applyPendingUpdates();
    for (const PluginInstallResult& result : results) {
        if (!result.success) {
            updateErrors.insert(result.pluginId, result.errorString);
            // The digest stays with a staged copy kept for the next start, so a later
            // successful move still runs it without asking again. A discarded copy takes
            // its digest with it, and it can never vouch for a later package with the same id.
            const QString pendingDir = PluginInstaller::pendingUpdateDir(result.pluginId);
            if (pendingDir.isEmpty() || !QFileInfo::exists(pendingDir)) {
                _recordStore.setStagedPluginDigest(result.pluginId, QString());
            }
            continue;
        }

        const QString stagedDigest = _recordStore.stagedPluginDigest(result.pluginId);
        _recordStore.setStagedPluginDigest(result.pluginId, QString());

        // The digest covers content only, not paths, so the staged files still match it
        // after the move — unless they were edited while staged, and then the trust gate
        // asks again. A package staged by some other route has no digest and asks too.
        if (!stagedDigest.isEmpty()) {
            _recordStore.setApprovedPluginDigest(result.pluginId, stagedDigest);
        }
    }
    return updateErrors;
}

void QGCPluginManager::_processInspected(const QList<PluginLoadInfo>& infos)
{
    for (const PluginLoadInfo& info : infos) {
        PluginLoadInfo record = info;
        const QString pluginId = record.manifest.id;
        qCDebug(QGCPluginManagerLog) << "Processing plugin:" << pluginId << "from" << record.filePath;

        if (!pluginId.isEmpty() && _recordStore.find(pluginId)) {
            record.state = PluginState::Failed;
            record.errorString = QStringLiteral("duplicate plugin id: %1").arg(pluginId);
            qCWarning(QGCPluginManagerLog) << "  -" << record.errorString << "(" << record.filePath << ")";
            _recordStore.append(record);
            continue;
        }

        // Failed records without a readable manifest have no id to key settings by.
        // Enabled by default across the board: what gates an untrusted plugin is the
        // consent model (PluginTrustGate::applyTrustGate, D10), not the enabled Fact.
        if (!pluginId.isEmpty()) {
            _recordStore.registerPlugin(pluginId, record.manifest.name, true);
        }

        PluginTrustGate::applyTrustGate(record, _recordStore);

        if (record.state == PluginState::Discovered) {
            _activateIfEnabled(record);
        } else if (record.state == PluginState::NeedsApproval) {
            qCDebug(QGCPluginManagerLog) << "  - Awaiting approval:" << pluginId << "-" << record.errorString;
        } else {
            qCWarning(QGCPluginManagerLog) << "  - Not activating:" << record.errorString;
        }

        _recordStore.append(record);
    }

    _notifyRecordsChanged();
}

void QGCPluginManager::_ensureHostServices()
{
    if (_hostServices) {
        return;
    }

    // Built on first activation (still before the QML engine exists) so paths
    // that never activate a plugin — disabled sets, unit tests with manifest
    // fixtures — don't touch the wrapped singletons.
    _hostServices = new QGCHostServicesImpl(this);
    _hostServices->registerService(QGCReplayServiceId, new QGCReplayServiceImpl(_hostServices));
    _hostServices->registerService(QGCTelemetryLoggingServiceId, new QGCTelemetryLoggingServiceImpl(_hostServices));
    _hostServices->registerService(QGCVehicleServiceId, new QGCVehicleServiceImpl(_hostServices));
    _hostServices->registerService(QGCMissionServiceId, new QGCMissionServiceImpl(_hostServices));
    _hostServices->registerService(QGCParameterServiceId, new QGCParameterServiceImpl(_hostServices));
    _hostServices->registerService(QGCParameterDiffServiceId, new QGCParameterDiffServiceImpl(_hostServices));
    _hostServices->registerService(QGCGeoTagServiceId, new QGCGeoTagServiceImpl(_hostServices));
    _hostServices->registerService(QGCAppServiceId, new QGCAppServiceImpl(_hostServices));
#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    // Mobile builds have no Log Viewer page (see QGCCorePlugin::analyzePages)
    _hostServices->registerService(QGCLogViewerServiceId, new QGCLogViewerServiceImpl(_hostServices));
    qCDebug(QGCPluginManagerLog) << "Host service ready:" << QGCLogViewerServiceId;
#endif
    qCDebug(QGCPluginManagerLog) << "Host services ready:" << QGCReplayServiceId << QGCTelemetryLoggingServiceId << QGCVehicleServiceId << QGCMissionServiceId
                                 << QGCParameterServiceId << QGCParameterDiffServiceId << QGCGeoTagServiceId << QGCAppServiceId;
}

void QGCPluginManager::_activateRecord(PluginLoadInfo& record)
{
    // Crash sentinel: if the process dies anywhere inside this activation (dlopen,
    // static initializers, init(), contribution wiring), the synced id lingers and
    // the next boot quarantines the plugin instead of crash-looping.
    const auto clearSentinel = _recordStore.armLoadingSentinel(record.manifest.id);

    QGCPluginLoader::activate(record);

    if (record.state != PluginState::Active) {
        qCWarning(QGCPluginManagerLog) << "Failed to activate plugin:" << record.filePath << "-" << record.errorString;
        return;
    }

    QGCPlugin* plugin = record.plugin;
    const QString pluginId = record.manifest.id;

    qCDebug(QGCPluginManagerLog) << "  - Activated" << pluginId << "build marker:" << (record.buildMarker.isEmpty() ? QStringLiteral("<none>") : record.buildMarker);

    // Tier qml packages have no binary — nothing to init() or query for a replay
    // extension; their contributions came entirely from the manifest (D1).
    if (plugin) {
        record.staleImage = _mapBinaryAndDetectStaleImage(record.filePath);
        if (record.staleImage) {
            qCWarning(QGCPluginManagerLog) << "Plugin" << pluginId << "was replaced on disk after this process mapped it; the previously loaded build"
                                           << "keeps executing until QGroundControl restarts -" << record.filePath;
        }

        _ensureHostServices();
        plugin->init(_hostServices);

        // Diagnostics only — registering _replayExtension is _recalcReplayExtension()'s
        // job alone (single owner, Pillar 2; it runs right after via
        // _notifyRecordsChanged() and picks in _records list order, "first wins").
        if (record.contributions.providesReplayExtension) {
            QGCReplayExtension* ext = plugin->replayExtension();
            if (!ext) {
                qCWarning(QGCPluginManagerLog) << "Plugin" << pluginId << "declares a replay extension in its manifest but provides none";
            } else if (_replayExtension && _replayExtension != ext) {
                qCWarning(QGCPluginManagerLog) << "Plugin" << pluginId << "provides a replay extension, but one is already registered by another plugin"
                                               << "- ignoring (first registration wins)";
            }
        }
    }

    _invalidateQmlCache(record);
    _addContributions(record);
}

bool QGCPluginManager::_mapBinaryAndDetectStaleImage(const QString& filePath)
{
    // Size and modification time, not a content hash: this runs on every activation,
    // and an install (or a rebuild over a deployed plugin) always rewrites both.
    const QFileInfo info(filePath);
    const QString fingerprint = QStringLiteral("%1/%2").arg(info.size()).arg(info.lastModified(QTimeZone::UTC).toMSecsSinceEpoch());

    const auto mapped = _mappedBinaries.constFind(filePath);
    if (mapped == _mappedBinaries.constEnd()) {
        _mappedBinaries.insert(filePath, fingerprint);
        return false;
    }

    // Deliberately not refreshed on a mismatch: the mapped image still corresponds to
    // the fingerprint taken when it was mapped, and QPluginLoader keys its instance
    // cache by path, so every later activation of this path reuses that same image.
    return (*mapped != fingerprint);
}

void QGCPluginManager::_invalidateQmlCache(const PluginLoadInfo& record)
{
    // A plugin's QML arrives with its library: the resources are registered by the
    // dlopen above, long after the engine started resolving QML. The QML type loader
    // caches a file listing per directory, so anything registered into a directory it
    // has already enumerated stays invisible for the life of the engine — the plugin
    // loads, its panels render blank, and nothing reports an error. Clearing the
    // component cache is the only invalidation Qt offers; trimComponentCache() and
    // re-adding the import path do not clear it.
    //
    // Ordering is load-bearing: _addContributions() below emits the contribution
    // signals, and the QML side fetches the new urls synchronously inside those
    // emissions. Clearing afterwards is too late for the first render.
    //
    // Deactivation deliberately has no matching clear: the cache is engine-wide, so
    // dropping it would recompile every component in the app, and nothing needs it —
    // a cached compilation unit instantiates nothing by itself, and the views let go
    // of the departing panels when their contributions are removed.
    if (!_qmlEngine || !record.contributions.contributesQml()) {
        return;
    }

    qCDebug(QGCPluginManagerLog) << "  - Clearing QML component cache for:" << record.manifest.id;
    _qmlEngine->clearComponentCache();
}

void QGCPluginManager::_addContributions(const PluginLoadInfo& record)
{
    const PluginContributions& contributions = record.contributions;

    if (!contributions.toolMenuItem.isEmpty()) {
        qCDebug(QGCPluginManagerLog) << "  - Provides menu item:" << contributions.toolMenuItem["title"];
        _toolMenuItems.append(contributions.toolMenuItem);
        emit toolMenuItemsChanged();
    }

    if (!contributions.flyViewPanelItem.isEmpty()) {
        qCDebug(QGCPluginManagerLog) << "  - Provides fly-view panel:" << contributions.flyViewPanelItem["panelUrl"];
        _flyViewPanelItems.append(contributions.flyViewPanelItem);
        emit flyViewPanelItemsChanged();
    }

    if (!contributions.flyViewMapItem.isEmpty()) {
        qCDebug(QGCPluginManagerLog) << "  - Provides fly-view map item:" << contributions.flyViewMapItem["source"];
        _flyViewMapItems.append(contributions.flyViewMapItem);
        emit flyViewMapItemsChanged();
    }

    if (!contributions.planViewPanelItem.isEmpty()) {
        qCDebug(QGCPluginManagerLog) << "  - Provides plan-view panel:" << contributions.planViewPanelItem["panelUrl"];
        _planViewPanelItems.append(contributions.planViewPanelItem);
        emit planViewPanelItemsChanged();
    }
}

void QGCPluginManager::_deactivateRecord(PluginLoadInfo& record)
{
    // _activateRecord() run backwards. The order is the point, not tidiness: the
    // plugin object must die last, once nothing the host handed to QML can still
    // call into it.

    // The record gives up the instance before anything below emits. Everything from
    // here on is serviced synchronously by QML, and a slot that reads this record
    // (or a recalc that walks the store) must not find a plugin that is on its way
    // out. The instance itself stays alive in `plugin` — steps 1 and 2 still run
    // against a live object.
    QGCPlugin* const plugin = record.plugin;
    record.plugin = nullptr;
    record.state = PluginState::Disabled;

    // 1. Drop the host's derived pointers into the plugin before the object behind
    //    them goes away. This cannot wait for the caller's _notifyRecordsChanged():
    //    reloadPlugin() and installPlugin() dlopen and activate a new build first,
    //    and _addContributions()'s signals let QML read replayExtension in between.
    _recalcReplayExtension();
    _recalcLoggingController();

    // 2. Inverse of _addContributions(). The QML side services these signals
    //    synchronously, so this emission is what makes the views let go of the
    //    departing panels, and it must happen while the plugin is still alive.
    _removeContributionsForPlugin(record.manifest.id);

    // 3. Inverse of activate()/init(). The library mapping itself stays — see
    //    QGCPluginLoader::activate() — so cleanup() is the only thing standing
    //    between a re-enable and duplicated wiring.
    if (plugin) {
        plugin->cleanup();
        delete plugin;
    }
}

void QGCPluginManager::_removeContributionsForPlugin(const QString& pluginId)
{
    // Remove all tool menu items for this plugin
    for (int i = _toolMenuItems.size() - 1; i >= 0; --i) {
        if (_toolMenuItems[i].toMap()["pluginId"].toString() == pluginId) {
            _toolMenuItems.removeAt(i);
        }
    }
    emit toolMenuItemsChanged();

    // Remove fly-view panel item for this plugin
    for (int i = _flyViewPanelItems.size() - 1; i >= 0; --i) {
        if (_flyViewPanelItems[i].toMap()["pluginId"].toString() == pluginId) {
            _flyViewPanelItems.removeAt(i);
        }
    }
    emit flyViewPanelItemsChanged();

    // Signalled only on a change: the map makes every item in the list again
    if (_flyViewMapItems.removeIf([&pluginId](const QVariant& item) { return item.toMap()["pluginId"].toString() == pluginId; }) > 0) {
        emit flyViewMapItemsChanged();
    }

    // Remove plan-view panel item for this plugin
    for (int i = _planViewPanelItems.size() - 1; i >= 0; --i) {
        if (_planViewPanelItems[i].toMap()["pluginId"].toString() == pluginId) {
            _planViewPanelItems.removeAt(i);
        }
    }
    emit planViewPanelItemsChanged();
}

void QGCPluginManager::setPluginEnabled(const QString& pluginId, bool enabled)
{
    PluginLoadInfo* record = _recordStore.find(pluginId);
    if (!record) {
        qCWarning(QGCPluginManagerLog) << "Plugin not found:" << pluginId;
        return;
    }

    // Persist the setting; QML sliders may already have written it, which is fine
    Fact* fact = _recordStore.pluginEnabledFact(pluginId);
    if (fact && fact->rawValue().toBool() != enabled) {
        fact->setRawValue(enabled);
    }

    if (enabled) {
        if (record->state == PluginState::Quarantined && record->manifest.id == _recordStore.crashedPluginId()) {
            // Re-enable is the one path out of crash quarantine: clear the marker and
            // route back through the trust gate — consent may still be required.
            qCDebug(QGCPluginManagerLog) << "Clearing crash quarantine for:" << pluginId;
            _recordStore.clearCrashQuarantine();
            record->state = PluginState::Discovered;
            record->errorString.clear();
            PluginTrustGate::applyTrustGate(*record, _recordStore);
            if (record->state == PluginState::Discovered) {
                _activateRecord(*record);
            }
            _notifyRecordsChanged();
        } else if (record->state == PluginState::Disabled || record->state == PluginState::Discovered) {
            qCDebug(QGCPluginManagerLog) << "Enabling plugin:" << pluginId;
            _activateRecord(*record);
            _notifyRecordsChanged();
        }
    } else {
        if (record->state == PluginState::Active) {
            qCDebug(QGCPluginManagerLog) << "Disabling plugin:" << pluginId;
            _deactivateRecord(*record);
            _notifyRecordsChanged();
        } else if (record->state == PluginState::Discovered) {
            record->state = PluginState::Disabled;
        }
    }
}

void QGCPluginManager::reloadPlugin(const QString& pluginId)
{
    qCDebug(QGCPluginManagerLog) << "Reloading plugin:" << pluginId;

    PluginLoadInfo* record = _recordStore.find(pluginId);
    if (!record) {
        qCWarning(QGCPluginManagerLog) << "Plugin not found for reload:" << pluginId;
        return;
    }

    if (record->state == PluginState::Active) {
        _deactivateRecord(*record);
    }

    // Re-inspect the stored path only: the manifest may have changed on disk. A
    // package re-inspects via its directory (the sidecar qgcplugin.json governs
    // identity/contributions), not the resolved binary path inspect() expects.
    PluginLoadInfo fresh = record->packageDir.isEmpty() ? QGCPluginLoader::inspect(record->filePath) : QGCPluginLoader::inspectPackage(record->packageDir);
    fresh.plugin = nullptr;

    if (fresh.manifest.id != pluginId) {
        // The file no longer declares this plugin (id changed or manifest unreadable).
        // Keep the record's identity so the settings key and id lookups stay coherent;
        // a plugin with a new id is picked up on restart.
        record->state = PluginState::Failed;
        record->errorString = fresh.manifest.id.isEmpty() ? fresh.errorString : QStringLiteral("plugin id changed on disk (now %1); restart to load it").arg(fresh.manifest.id);
        qCWarning(QGCPluginManagerLog) << "Reload inspection failed:" << record->filePath << "-" << record->errorString;
    } else {
        PluginTrustGate::applyTrustGate(fresh, _recordStore);

        if (fresh.state == PluginState::Discovered) {
            _activateIfEnabled(fresh);
        } else if (fresh.state != PluginState::NeedsApproval) {
            qCWarning(QGCPluginManagerLog) << "Reload inspection failed:" << record->filePath << "-" << fresh.errorString;
        }
        *record = fresh;
    }

    _notifyRecordsChanged();
}

QString QGCPluginManager::installPlugin(const QString& zipPath)
{
    qCDebug(QGCPluginManagerLog) << "Installing plugin from:" << zipPath;

    QStringList installedIds;
    for (const PluginLoadInfo& record : _recordStore.records()) {
        installedIds.append(record.manifest.id);
    }

    const PluginInstallResult installResult = PluginInstaller::installFromFile(zipPath, installedIds);
    if (!installResult.success) {
        qCWarning(QGCPluginManagerLog) << "Install failed:" << installResult.errorString;
        return installResult.errorString;
    }

    // The package just installed is the newest request; an update staged earlier must
    // not replace it at the next start.
    _discardPendingUpdate(installResult.pluginId);

    // Replacing an existing install: drop the old record (deactivating first) so the
    // freshly-inspected one below isn't rejected as a duplicate id.
    const QString packageDir = QDir(PluginInstaller::userPluginsDir()).filePath(installResult.pluginId);
    QList<PluginLoadInfo> toInspect = {QGCPluginLoader::inspectPackage(packageDir)};
    PluginLoadInfo* existing = _recordStore.find(installResult.pluginId);
    if (existing) {
        if (existing->state == PluginState::Active) {
            _deactivateRecord(*existing);
        }
        // A hand-dropped package may sit in a folder not named after its id. Left there, it would
        // compete with the new package for the id at the next start. One that cannot be deleted
        // stays listed, as a duplicate.
        for (const PluginLoadInfo& record : _recordStore.records()) {
            if ((record.manifest.id != installResult.pluginId) || record.packageDir.isEmpty() || !PluginTrustGate::isUserDirPlugin(record) ||
                !QFileInfo::exists(record.packageDir) || isSameDirectory(record.packageDir, packageDir)) {
                continue;
            }
            if (!PluginInstaller::removePackage(record.packageDir).success) {
                toInspect.append(QGCPluginLoader::inspectPackage(record.packageDir));
            }
        }
        _recordStore.removeIf([&installResult](const PluginLoadInfo& r) { return r.manifest.id == installResult.pluginId; });
    }

    _processInspected(toInspect);

    // Picking the file in the install dialog is the explicit consent D10 asks for
    // (same intent reasoning as D14), so route the fresh record through the one
    // approval flow rather than making the user re-approve on the same page.
    PluginLoadInfo* installed = _recordStore.find(installResult.pluginId);
    if (installed && installed->state == PluginState::NeedsApproval) {
        approvePlugin(installResult.pluginId);
        installed = _recordStore.find(installResult.pluginId);
        if (installed && installed->state == PluginState::NeedsApproval) {
            return tr("Installed, but could not be auto-approved: %1").arg(installed->errorString);
        }
    }

    return QString();
}

QString QGCPluginManager::stagePluginUpdate(const QString& pluginId, const QString& zipPath)
{
    qCDebug(QGCPluginManagerLog) << "Staging update of" << pluginId << "from:" << zipPath;

    const PluginInstallResult stageResult = PluginInstaller::stageUpdate(pluginId, zipPath);
    if (!stageResult.success) {
        qCWarning(QGCPluginManagerLog) << "Staging failed:" << stageResult.errorString;
        return stageResult.errorString;
    }

    // Consent is keyed to content (D10), so a digest that cannot be computed is an
    // update that cannot be vouched for after the restart: fail closed.
    const PluginLoadInfo staged = QGCPluginLoader::inspectPackage(PluginInstaller::pendingUpdateDir(stageResult.pluginId));
    const QString digest = PluginTrustGate::consentDigest(staged);
    if (digest.isEmpty()) {
        _discardPendingUpdate(stageResult.pluginId);
        qCWarning(QGCPluginManagerLog) << "Could not read the staged update of" << stageResult.pluginId << "to record consent";
        return tr("Could not read the staged update to record consent");
    }
    _recordStore.setStagedPluginDigest(stageResult.pluginId, digest);

    // knownPlugins() now reports the staged update.
    emit loadedPluginsChanged();

    return QString();
}

void QGCPluginManager::_discardPendingUpdate(const QString& pluginId)
{
    if (!PluginInstaller::discardPendingUpdate(pluginId)) {
        qCWarning(QGCPluginManagerLog) << "Could not discard the update staged for" << pluginId;
    }
    _recordStore.setStagedPluginDigest(pluginId, QString());
}

QString QGCPluginManager::removePlugin(const QString& pluginId)
{
    qCDebug(QGCPluginManagerLog) << "Removing plugin:" << pluginId;

    // The record that owns the id is the one the settings page offers to remove. Its own
    // package directory is deleted, never a path built from the id.
    PluginLoadInfo* record = _recordStore.find(pluginId);
    if (!record || !_isRemovable(*record)) {
        const QString error = QStringLiteral("no installed package with id '%1'").arg(pluginId);
        qCWarning(QGCPluginManagerLog) << "Remove failed:" << error;
        return error;
    }
    const QString packageDir = record->packageDir;

    // A loaded plugin's binary must be deactivated before its files can be deleted
    // (mapped-in-process dylibs can't be removed on some platforms while active).
    const bool wasActive = record->state == PluginState::Active;
    if (wasActive) {
        _deactivateRecord(*record);
    }

    const PluginInstallResult removeResult = PluginInstaller::removePackage(packageDir);
    if (!removeResult.success) {
        qCWarning(QGCPluginManagerLog) << "Remove failed:" << removeResult.errorString;
        // Deletion didn't happen: put the plugin back the way it was rather than
        // leaving it disabled with no recorded reason.
        if (wasActive) {
            _activateRecord(*record);
            _notifyRecordsChanged();
        }
        return removeResult.errorString;
    }

    // Only the removed package's record goes: a duplicate of the same id is still on disk.
    _recordStore.removeIf([&packageDir](const PluginLoadInfo& r) { return r.packageDir == packageDir; });

    // Removal revokes consent: a copy of the same content arriving later (by any
    // means) starts unapproved again rather than inheriting the old approval.
    _recordStore.setApprovedPluginDigest(pluginId, QString());

    // A staged update would otherwise bring the plugin back at the next start.
    _discardPendingUpdate(pluginId);

    _notifyRecordsChanged();

    return QString();
}

void QGCPluginManager::approvePlugin(const QString& pluginId)
{
    qCDebug(QGCPluginManagerLog) << "Approving plugin:" << pluginId;

    PluginLoadInfo* record = _recordStore.find(pluginId);
    if (!record || record->state != PluginState::NeedsApproval) {
        qCWarning(QGCPluginManagerLog) << "Plugin not awaiting approval:" << pluginId;
        return;
    }

#if defined(Q_OS_MACOS)
    const QString stripTarget = record->packageDir.isEmpty() ? record->filePath : record->packageDir;
    if (!PluginInstaller::stripQuarantine(stripTarget)) {
        qCWarning(QGCPluginManagerLog) << "Could not fully strip quarantine from" << pluginId << "- leaving unapproved";
        return;
    }
#endif

    // Consent is keyed to the plugin's content (D10): a digest we cannot compute is a
    // plugin we cannot vouch for on the next scan, so approval fails closed.
    const QString digest = PluginTrustGate::consentDigest(*record);
    if (digest.isEmpty()) {
        qCWarning(QGCPluginManagerLog) << "Could not read" << pluginId << "to record consent - leaving unapproved";
        return;
    }
    _recordStore.setApprovedPluginDigest(pluginId, digest);

    record->state = PluginState::Discovered;
    record->errorString.clear();

    _activateIfEnabled(*record);

    _notifyRecordsChanged();
}
