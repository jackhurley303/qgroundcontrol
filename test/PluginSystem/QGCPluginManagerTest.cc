#include "QGCPluginManagerTest.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QLocale>
#include <QtCore/QPointer>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopeGuard>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlContext>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickItem>

#include "Fact.h"
#include "MultiSignalSpy.h"
#include "PluginContributions.h"
#include "PluginInstaller.h"
#include "PluginInstallerTest.h"
#include "PluginSettings.h"
#include "PluginTestSupport.h"
#include "QGCPlugin.h"
#include "QGCPluginInterface.h"
#include "QGCPluginManager.h"
#include "QGCReplayExtension.h"
#include "SettingsManager.h"
#include "VideoManager.h"

#if defined(Q_OS_MACOS)
#include <sys/xattr.h>
#endif

namespace {

// A Discovered record whose file path does not exist: any (wrongful) activation
// attempt fails and flips the state to Failed, making it detectable.
PluginLoadInfo discoveredFixture(const QString& id, const QString& name)
{
    PluginLoadInfo info;
    info.filePath = QStringLiteral("/nonexistent/%1.dylib").arg(id);
    info.state = PluginState::Discovered;
    info.manifest.id = id;
    info.manifest.name = name;
    info.manifest.version = QVersionNumber(1, 0, 0);
    info.manifest.vendor = QStringLiteral("Test Org");
    info.manifest.tier = PluginManifest::Tier::HostPinned;
    info.manifest.apiVersion = QGCPluginApiVersion;
    return info;
}

using PluginTestSupport::kCrashedPluginIdKey;
using PluginTestSupport::kLoadingPluginIdKey;
using PluginTestSupport::pluginSettings;
using PluginTestSupport::testPluginFixturePath;
using PluginTestSupport::testPluginFixtureV2Path;

// Minimal stub satisfying QGCReplayExtension's pure virtuals. The emission-ordering
// test needs only its identity (pointer value).
class StubReplayExtension : public QGCReplayExtension
{
public:
    bool isActive() const override { return active; }
    QObject* logReplayLink() const override { return nullptr; }
    bool isPlaying() const override { return false; }
    qreal playbackSpeed() const override { return 1.0; }
    bool hasVideo() const override { return video; }
    QString videoUrl() const override { return QString(); }
    qreal videoOffsetSecs() const override { return 0.0; }
    qint64 videoPositionMs() const override { return 0; }
    qint64 videoDurationMs() const override { return 0; }
    void openFlight(QObject*) override {}
    void closeFlight() override {}
    void setPlaybackSpeed(qreal) override {}
    void seekTo(qreal) override {}
    void adjustVideoOffset(qreal) override {}

    bool active = false;
    bool video = false;
};

// A plugin whose replayExtension() always returns the same owned instance —
// for tests exercising _recalcReplayExtension()'s selection across records
// with a real (non-null) record.plugin.
class ReplayProvidingPlugin : public QGCPlugin
{
public:
    explicit ReplayProvidingPlugin(QObject* parent = nullptr)
        : QGCPlugin(parent)
        , _extension(new StubReplayExtension)
    {
        _extension->setParent(this);
    }
    QGCReplayExtension* replayExtension() const override { return _extension; }

private:
    StubReplayExtension* _extension;
};

// An Active record with a real plugin instance declaring a replay extension —
// unlike discoveredFixture(), this is what _recalcReplayExtension() actually
// scans for (record.plugin non-null, contributions.providesReplayExtension).
PluginLoadInfo activeReplayProviderFixture(const QString& id, QObject* parent)
{
    PluginLoadInfo info;
    info.filePath = QStringLiteral("/nonexistent/%1.dylib").arg(id);
    info.state = PluginState::Active;
    info.manifest.id = id;
    info.manifest.name = id;
    info.manifest.version = QVersionNumber(1, 0, 0);
    info.manifest.vendor = QStringLiteral("Test Org");
    info.manifest.tier = PluginManifest::Tier::HostPinned;
    info.manifest.apiVersion = QGCPluginApiVersion;
    info.contributions.providesReplayExtension = true;
    info.plugin = new ReplayProvidingPlugin(parent);
    return info;
}

}  // namespace

void QGCPluginManagerTest::init()
{
    TempDirectoryTest::init();

    // Redirects QStandardPaths::AppDataLocation (and therefore
    // PluginInstaller::userPluginsDir()) to a Qt-managed, test-scoped location instead
    // of the developer's real application-support directory.
    QStandardPaths::setTestModeEnabled(true);
    QDir(PluginInstaller::userPluginsDir()).removeRecursively();

    // Consent digests persist in QSettings across runs of this binary; the fixture
    // packages are byte-identical each run, so a stale approval would defeat the
    // first-sight assertions.
    QSettings settings;
    settings.remove(QStringLiteral("Plugins/ApprovedDigests"));
    settings.remove(QStringLiteral("Plugins/StagedDigests"));

    // Crash-sentinel keys also persist across runs; a lingering value from an earlier
    // test (or a real crash of this binary) would quarantine unrelated fixtures.
    settings.remove(QString::fromLatin1(kLoadingPluginIdKey));
    settings.remove(QString::fromLatin1(kCrashedPluginIdKey));
}

QString QGCPluginManagerTest::_writePackage(const QString& parentDir, const QString& id, const QString& tier, const QString& description)
{
    QJsonObject json;
    json[QStringLiteral("id")] = id;
    json[QStringLiteral("name")] = QStringLiteral("Test Package");
    json[QStringLiteral("version")] = QStringLiteral("1.0.0");
    json[QStringLiteral("vendor")] = QStringLiteral("Test Org");
    json[QStringLiteral("description")] = description;
    json[QStringLiteral("tier")] = tier;
    if (tier != QStringLiteral("qml")) {
        json[QStringLiteral("apiVersion")] = QGCPluginApiVersion;
    }
    QJsonObject hostVersion;
    hostVersion[QStringLiteral("min")] = QStringLiteral("5.0");
    hostVersion[QStringLiteral("max")] = QString();
    json[QStringLiteral("hostVersion")] = hostVersion;
    json[QStringLiteral("contributes")] = QJsonObject();

    const QDir packageDir(QDir(parentDir).filePath(id));
    if (!QDir().mkpath(packageDir.absolutePath())) {
        return QString();
    }
    QFile manifestFile(packageDir.filePath(QStringLiteral("qgcplugin.json")));
    if (!manifestFile.open(QIODevice::WriteOnly | QIODevice::Truncate) || manifestFile.write(QJsonDocument(json).toJson()) < 0) {
        return QString();
    }
    manifestFile.close();

    if (tier != QStringLiteral("qml")) {
        // inspectPackage() requires exactly one binary under bin/ and reads its Qt metadata
        // header (without loading it), so the binary must be a real Qt plugin.
        const QString binDir = packageDir.filePath(QStringLiteral("bin/macos-universal"));
        if (!QDir().mkpath(binDir)) {
            return QString();
        }
        const QString binaryPath = binDir + QStringLiteral("/libfixture.dylib");
        QFile::remove(binaryPath);
        if (!QFile::copy(testPluginFixturePath(), binaryPath)) {
            return QString();
        }
    }

    return packageDir.absolutePath();
}

void QGCPluginManagerTest::_disabledNeverActivated_test()
{
    const QString id = QStringLiteral("org.test.disabled");

    // User has the plugin disabled before this scan
    pluginSettings()->registerPlugin(id, QStringLiteral("Disabled Plugin"), true);
    pluginSettings()->pluginEnabledFact(id)->setRawValue(false);

    QGCPluginManager manager;
    manager._processInspected({discoveredFixture(id, QStringLiteral("Disabled Plugin"))});

    QCOMPARE(manager._recordStore.records().size(), 1);
    const PluginLoadInfo& record = manager._recordStore.records().first();
    // Disabled, not Failed: activation was never attempted on the bogus path
    QCOMPARE(record.state, PluginState::Disabled);
    QVERIFY(record.plugin == nullptr);
    QVERIFY(manager.loadedPlugins().isEmpty());
}

void QGCPluginManagerTest::_incompatibleRecorded_test()
{
    const QString id = QStringLiteral("org.test.incompatible");

    PluginLoadInfo fixture = discoveredFixture(id, QStringLiteral("Incompatible Plugin"));
    fixture.state = PluginState::Incompatible;
    fixture.errorString = QStringLiteral("requires host version >= 9.9");

    QGCPluginManager manager;
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("requires host version"));
    manager._processInspected({fixture});
    verifyExpectedLogMessage();

    const PluginLoadInfo& record = manager._recordStore.records().first();
    QCOMPARE(record.state, PluginState::Incompatible);
    QCOMPARE(record.errorString, QStringLiteral("requires host version >= 9.9"));
    QVERIFY(record.plugin == nullptr);
    // Incompatible plugins are still registered so their setting persists
    QVERIFY(pluginSettings()->registeredPluginIds().contains(id));
}

void QGCPluginManagerTest::_settingsKeyedById_test()
{
    const QString id = QStringLiteral("org.test.alpha");
    const QString name = QStringLiteral("Alpha Display");

    QGCPluginManager manager;
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Failed to activate plugin"));
    manager._processInspected({discoveredFixture(id, name)});
    verifyExpectedLogMessage();

    // Fact is keyed by manifest id, not display name
    Fact* fact = pluginSettings()->pluginEnabledFact(id);
    QVERIFY(fact != nullptr);
    QVERIFY(pluginSettings()->pluginEnabledFact(name) == nullptr);
    QCOMPARE(fact->name(), id);

    // Display name comes from the record's manifest via the Fact label
    QCOMPARE(fact->label(), name);

    // Enabled by default, so activation was attempted and failed on the bogus path
    const PluginLoadInfo& record = manager._recordStore.records().first();
    QCOMPARE(record.state, PluginState::Failed);
    QVERIFY(!record.errorString.isEmpty());
    QVERIFY(record.plugin == nullptr);
}

void QGCPluginManagerTest::_failedWithoutIdNotRegistered_test()
{
    PluginLoadInfo fixture;
    fixture.filePath = QStringLiteral("/nonexistent/garbage.dylib");
    fixture.state = PluginState::Failed;
    fixture.errorString = QStringLiteral("no plugin metadata found");

    const QStringList idsBefore = pluginSettings()->registeredPluginIds();

    QGCPluginManager manager;
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("no plugin metadata found"));
    manager._processInspected({fixture});
    verifyExpectedLogMessage();

    // Record kept for display purposes, but no settings key without an id
    QCOMPARE(manager._recordStore.records().size(), 1);
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Failed);
    QCOMPARE(pluginSettings()->registeredPluginIds(), idsBefore);
}

void QGCPluginManagerTest::_duplicateIdFails_test()
{
    const QString id = QStringLiteral("org.test.duplicate");

    // Disabled so neither record attempts activation
    pluginSettings()->registerPlugin(id, QStringLiteral("Duplicate Plugin"), false);

    QGCPluginManager manager;
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("duplicate plugin id"));
    manager._processInspected({
        discoveredFixture(id, QStringLiteral("Duplicate Plugin")),
        discoveredFixture(id, QStringLiteral("Duplicate Plugin")),
    });
    verifyExpectedLogMessage();

    QCOMPARE(manager._recordStore.records().size(), 2);
    QCOMPARE(manager._recordStore.records()[0].state, PluginState::Disabled);
    QCOMPARE(manager._recordStore.records()[1].state, PluginState::Failed);
    QVERIFY(manager._recordStore.records()[1].errorString.contains(QStringLiteral("duplicate")));
}

void QGCPluginManagerTest::_setPluginEnabledPersistsAndReconciles_test()
{
    const QString id = QStringLiteral("org.test.toggle");

    pluginSettings()->registerPlugin(id, QStringLiteral("Toggle Plugin"), false);

    QGCPluginManager manager;
    manager._processInspected({discoveredFixture(id, QStringLiteral("Toggle Plugin"))});
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Disabled);

    // Enabling persists the Fact and attempts activation, which fails on the bogus path
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Failed to activate plugin"));
    manager.setPluginEnabled(id, true);
    verifyExpectedLogMessage();
    QVERIFY(pluginSettings()->isPluginEnabled(id));
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Failed);
    QVERIFY(!manager._recordStore.records().first().errorString.isEmpty());

    // Disabling persists the Fact; idempotent on a plugin that never activated
    manager.setPluginEnabled(id, false);
    QVERIFY(!pluginSettings()->isPluginEnabled(id));
    QVERIFY(manager._recordStore.records().first().plugin == nullptr);

    // Unknown id warns without side effects
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Plugin not found"));
    manager.setPluginEnabled(QStringLiteral("org.test.unknown"), true);
    verifyExpectedLogMessage();
    QCOMPARE(manager._recordStore.records().size(), 1);
}

void QGCPluginManagerTest::_reloadUnknownId_test()
{
    QGCPluginManager manager;
    manager._processInspected({});

    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Plugin not found for reload"));
    manager.reloadPlugin(QStringLiteral("org.test.nope"));
    verifyExpectedLogMessage();
    QVERIFY(manager._recordStore.records().isEmpty());
}

void QGCPluginManagerTest::_reloadKeepsIdentityOnFailedInspect_test()
{
    const QString id = QStringLiteral("org.test.reload");

    pluginSettings()->registerPlugin(id, QStringLiteral("Reload Plugin"), false);

    QGCPluginManager manager;
    manager._processInspected({discoveredFixture(id, QStringLiteral("Reload Plugin"))});
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Disabled);

    // Re-inspection of the bogus path fails; the record must keep its manifest id
    // so the settings key and id lookups stay coherent
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Reload inspection failed"));
    manager.reloadPlugin(id);
    verifyExpectedLogMessage();
    QCOMPARE(manager._recordStore.records().size(), 1);
    QCOMPARE(manager._recordStore.records().first().manifest.id, id);
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Failed);
    QVERIFY(!manager._recordStore.records().first().errorString.isEmpty());
    QVERIFY(manager._recordStore.find(id) != nullptr);
}

void QGCPluginManagerTest::_knownPluginsReflectsRecords_test()
{
    const QString activeId = QStringLiteral("org.test.active");
    const QString incompatibleId = QStringLiteral("org.test.knownincompatible");

    PluginLoadInfo activeFixture = discoveredFixture(activeId, QStringLiteral("Active Plugin"));
    activeFixture.state = PluginState::Active;
    activeFixture.manifest.description = QStringLiteral("Does things");

    PluginLoadInfo incompatibleFixture = discoveredFixture(incompatibleId, QStringLiteral("Incompatible Plugin"));
    incompatibleFixture.state = PluginState::Incompatible;
    incompatibleFixture.errorString = QStringLiteral("requires host version >= 9.9");

    QGCPluginManager manager;
    manager._recordStore.records() = {activeFixture, incompatibleFixture};

    const QVariantList known = manager.knownPlugins();
    QCOMPARE(known.size(), 2);

    const QVariantMap activeInfo = known[0].toMap();
    QCOMPARE(activeInfo["id"].toString(), activeId);
    QCOMPARE(activeInfo["name"].toString(), QStringLiteral("Active Plugin"));
    QCOMPARE(activeInfo["version"].toString(), QStringLiteral("1.0.0"));
    QCOMPARE(activeInfo["vendor"].toString(), QStringLiteral("Test Org"));
    QCOMPARE(activeInfo["description"].toString(), QStringLiteral("Does things"));
    QCOMPARE(activeInfo["state"].toString(), QStringLiteral("Active"));
    QCOMPARE(activeInfo["statusText"].toString(), QStringLiteral("Active"));

    const QVariantMap incompatibleInfo = known[1].toMap();
    QCOMPARE(incompatibleInfo["state"].toString(), QStringLiteral("Incompatible"));
    QVERIFY(incompatibleInfo["statusText"].toString().contains(QStringLiteral("requires host version >= 9.9")));
}

// The three sources differ in what a user can do with the plugin, so each has to be
// named from the record alone: a bundled one is neither removable nor rebuildable, an
// installed package is removable, a dev-loop bare dylib is the build system's.
// isUserDirPlugin() compares directories only, so these fixtures need no files on disk.
void QGCPluginManagerTest::_sourceTextNamesWhoManagesThePlugin_test()
{
    const QDir userDir(PluginInstaller::userPluginsDir());
    QGCPluginManager manager;

    PluginLoadInfo bundled = discoveredFixture(QStringLiteral("org.test.bundled"), QStringLiteral("Bundled"));
    QCOMPARE(manager._sourceText(bundled), QStringLiteral("Bundled"));

    PluginLoadInfo devLoop = discoveredFixture(QStringLiteral("org.test.devloop"), QStringLiteral("Dev Loop"));
    devLoop.filePath = userDir.filePath(QStringLiteral("libDevLoop.dylib"));
    QCOMPARE(manager._sourceText(devLoop), QStringLiteral("Development build"));

    // A package is identified by packageDir, and its filePath points at the binary
    // *inside* it — so the record must be judged by the container, not the binary.
    PluginLoadInfo installed = discoveredFixture(QStringLiteral("org.test.installed"), QStringLiteral("Installed"));
    installed.packageDir = userDir.filePath(QStringLiteral("org.test.installed"));
    installed.filePath = installed.packageDir + QStringLiteral("/bin/macos-universal/libInstalled.dylib");
    QCOMPARE(manager._sourceText(installed), QStringLiteral("Installed"));
}

// An absent build line must mean "no build can be named here", never "this plugin
// declined to say" — the two were indistinguishable before, which is how a stale
// dylib from a deleted plugin sat in the list looking like every other row.
void QGCPluginManagerTest::_buildTextOnlyWhereABuildCanBeNamed_test()
{
    QGCPluginManager manager;

    // Never activated: the marker is only ever read off a mapped image, so its
    // absence here says nothing about the build.
    PluginLoadInfo disabled = discoveredFixture(QStringLiteral("org.test.disabled"), QStringLiteral("Disabled"));
    disabled.state = PluginState::Disabled;
    QVERIFY(manager._buildText(disabled).isEmpty());

    // Tier qml has no binary at all to carry a marker.
    PluginLoadInfo qmlTier = discoveredFixture(QStringLiteral("org.test.qml"), QStringLiteral("Qml Tier"));
    qmlTier.state = PluginState::Active;
    qmlTier.manifest.tier = PluginManifest::Tier::Qml;
    QVERIFY(manager._buildText(qmlTier).isEmpty());

    // Active with a binary but no marker symbol: built without the marker, and that
    // must be visible rather than silently absent.
    PluginLoadInfo unmarked = discoveredFixture(QStringLiteral("org.test.unmarked"), QStringLiteral("Unmarked"));
    unmarked.state = PluginState::Active;
    QCOMPARE(manager._buildText(unmarked), QStringLiteral("Build unknown"));

    // A real marker renders its leading timestamp and drops the random tail.
    PluginLoadInfo marked = discoveredFixture(QStringLiteral("org.test.marked"), QStringLiteral("Marked"));
    marked.state = PluginState::Active;
    marked.buildMarker = QStringLiteral("20260815125124-uAtSAUK9gtc2S2fv");
    const QString expected = QObject::tr("Built %1").arg(QLocale().toString(QDateTime(QDate(2026, 8, 15), QTime(12, 51, 24)), QLocale::ShortFormat));
    QCOMPARE(manager._buildText(marked), expected);
    QVERIFY(!manager._buildText(marked).contains(QStringLiteral("uAtSAUK9gtc2S2fv")));

    // An unparseable marker falls back to showing it whole rather than dropping the
    // only build information there is.
    PluginLoadInfo odd = discoveredFixture(QStringLiteral("org.test.odd"), QStringLiteral("Odd"));
    odd.state = PluginState::Active;
    odd.buildMarker = QStringLiteral("not-a-timestamp");
    QCOMPARE(manager._buildText(odd), QStringLiteral("Build: not-a-timestamp"));
}

void QGCPluginManagerTest::_contributionsAddedAndRemoved_test()
{
    const QString id = QStringLiteral("org.test.contributor");

    PluginLoadInfo record = discoveredFixture(id, QStringLiteral("Contributor"));
    QJsonObject toolMenu;
    toolMenu[QStringLiteral("title")] = QStringLiteral("Contributor");
    toolMenu[QStringLiteral("source")] = QStringLiteral("qrc:/qml/ContributorView.qml");
    QJsonObject flyViewPanel;
    flyViewPanel[QStringLiteral("panel")] = QStringLiteral("qrc:/qml/ContributorFlyPanel.qml");
    QJsonObject contributes;
    contributes[QStringLiteral("toolMenu")] = toolMenu;
    contributes[QStringLiteral("flyViewPanel")] = flyViewPanel;
    record.manifest.contributes = contributes;

    QString error;
    record.contributions = PluginContributions::fromManifest(record.manifest, QString(), &error);
    QVERIFY(error.isEmpty());

    QGCPluginManager manager;
    manager._addContributions(record);

    QCOMPARE(manager.toolMenuItems().size(), 1);
    QCOMPARE(manager.toolMenuItems().first().toMap()["pluginId"].toString(), id);
    QCOMPARE(manager.flyViewPanelItems().size(), 1);
    QCOMPARE(manager.flyViewPanelItems().first().toMap()["panelUrl"].toString(), QStringLiteral("qrc:/qml/ContributorFlyPanel.qml"));
    QVERIFY(manager.planViewPanelItems().isEmpty());

    manager._removeContributionsForPlugin(id);
    QVERIFY(manager.toolMenuItems().isEmpty());
    QVERIFY(manager.flyViewPanelItems().isEmpty());
}

// Runs the block the Fly View map uses, against the manager it binds to
void QGCPluginManagerTest::_flyViewMapItems_test()
{
    const auto writeQml = [this](const QString& fileName, const QByteArray& qml) {
        QFile file(tempPath(fileName));
        if (!file.open(QIODevice::WriteOnly) || file.write(qml) != qml.size()) {
            return QString();
        }
        return QUrl::fromLocalFile(file.fileName()).toString();
    };
    const auto mapRecord = [](const QString& id, const QString& source) {
        PluginLoadInfo record = discoveredFixture(id, id);
        record.manifest.contributes = QJsonObject{{QStringLiteral("flyViewMap"), QJsonObject{{QStringLiteral("source"), source}}}};
        record.contributions = PluginContributions::fromManifest(record.manifest, QString());
        return record;
    };

    const QString goodUrl = writeQml(QStringLiteral("Good.qml"),
                                     "import QtQuick\n"
                                     "Item { objectName: 'good'; property var scene; property var surfaceModel }\n");
    const QString brokenUrl = writeQml(QStringLiteral("Broken.qml"), "import QtQuick\nItem {\n");
    const QString bareUrl = writeQml(QStringLiteral("Bare.qml"), "import QtQuick\nItem { objectName: 'bare' }\n");
    QVERIFY(!goodUrl.isEmpty() && !brokenUrl.isEmpty() && !bareUrl.isEmpty());

    QQmlEngine engine;
    engine.addImportPath(QStringLiteral("qrc:/qml"));
    QQmlComponent component(&engine);
    component.setData(
        "import QtQuick\n"
        "import QGroundControl.FlyView\n"
        "Item { FlyViewPluginMapItems { scene: 'theScene'; surfaceModel: 'theSurface' } }\n",
        QUrl());
    QScopedPointer<QObject> object(component.create());
    QVERIFY2(object, qPrintable(component.errorString()));
    QQuickItem* const map = qobject_cast<QQuickItem*>(object.data());

    const auto loadedItem = [map](const QString& name) -> QQuickItem* {
        for (QQuickItem* loader : map->childItems()) {
            for (QQuickItem* item : loader->childItems()) {
                if (item->objectName() == name) {
                    return item;
                }
            }
        }
        return nullptr;
    };

    QGCPluginManager* const manager = QGCPluginManager::instance();
    const QString brokenId = QStringLiteral("org.test.broken");
    const QString goodId = QStringLiteral("org.test.good");
    const QString bareId = QStringLiteral("org.test.bare");
    const auto removeAll = qScopeGuard([&]() {
        for (const QString& id : {brokenId, goodId, bareId}) {
            manager->_removeContributionsForPlugin(id);
        }
    });

    // A broken item costs only itself
    ignoreLogMessage("default", QtWarningMsg, QRegularExpression("Broken.qml"));
    manager->_addContributions(mapRecord(brokenId, brokenUrl));
    manager->_addContributions(mapRecord(goodId, goodUrl));
    QQuickItem* const good = loadedItem(QStringLiteral("good"));
    QVERIFY(good);
    QCOMPARE(good->property("scene").toString(), QStringLiteral("theScene"));
    QCOMPARE(good->property("surfaceModel").toString(), QStringLiteral("theSurface"));

    // A plugin with no map item leaves the items of the others alone
    manager->_removeContributionsForPlugin(QStringLiteral("org.test.unrelated"));
    QCOMPARE(loadedItem(QStringLiteral("good")), good);

    // Removal cuts the item off at once: its plugin is deleted before the event loop runs again
    const QPointer<QQuickItem> departing(good);
    manager->_removeContributionsForPlugin(goodId);
    QVERIFY(!loadedItem(QStringLiteral("good")));
    QVERIFY(departing);
    QVERIFY(!departing->parentItem());
    QVERIFY(!qmlContext(departing)->isValid());

    manager->_addContributions(mapRecord(goodId, goodUrl));
    QVERIFY(loadedItem(QStringLiteral("good")));

    // An item which declares neither property still loads, and the engine says what it was not given
    ignoreLogMessage("default", QtWarningMsg, QRegularExpression("non-existent property"));
    expectLogMessage("default", QtWarningMsg, QRegularExpression("non-existent property \"scene\""));
    manager->_addContributions(mapRecord(bareId, bareUrl));
    verifyExpectedLogMessage();
    QVERIFY(loadedItem(QStringLiteral("bare")));
}

void QGCPluginManagerTest::_loggingControllerFromManifest_test()
{
    const QString id = QStringLiteral("org.test.logger");

    // The claim is manifest data: no plugin instance exists, only a record state
    PluginLoadInfo record = discoveredFixture(id, QStringLiteral("Logger"));
    record.state = PluginState::Active;
    record.contributions.controlsTelemetryLogging = true;

    QGCPluginManager manager;
    manager._recordStore.records() = {record};
    manager._recalcLoggingController();
    QVERIFY(manager.hasLoggingController());

    // The claim only counts while the plugin is active
    manager._recordStore.records().first().state = PluginState::Disabled;
    manager._recalcLoggingController();
    QVERIFY(!manager.hasLoggingController());
}

void QGCPluginManagerTest::_notifyEpilogueEmitsOnce_test()
{
    const QString id = QStringLiteral("org.test.notifyepilogue");

    // Registered disabled so the first scan below records it as Disabled rather
    // than attempting (and failing) activation, keeping it in the
    // Disabled/Discovered class that setPluginEnabled(true) below can re-activate.
    pluginSettings()->registerPlugin(id, QStringLiteral("Notify Plugin"), false);

    QGCPluginManager manager;
    MultiSignalSpy spy;
    QVERIFY(spy.init(&manager, {"loadedPluginsChanged", "replayExtensionChanged"}));

    // Discovery: disabled, so no activation attempt — still exactly one epilogue run.
    manager._processInspected({discoveredFixture(id, QStringLiteral("Notify Plugin"))});
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Disabled);
    QVERIFY_SIGNAL_COUNT(spy, "loadedPluginsChanged", 1);
    QVERIFY_NO_SIGNAL(spy, "replayExtensionChanged");
    spy.clearAllSignals();

    // Enable: one activation attempt (fails on the bogus path), one epilogue run.
    // No plugin ever loads, so the replay extension never actually changes.
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Failed to activate plugin"));
    manager.setPluginEnabled(id, true);
    verifyExpectedLogMessage();
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Failed);
    QVERIFY_SIGNAL_COUNT(spy, "loadedPluginsChanged", 1);
    QVERIFY_NO_SIGNAL(spy, "replayExtensionChanged");
    spy.clearAllSignals();

    // Disable: state is Failed, not Active, so _deactivateRecord is never reached
    // and no epilogue runs at all here — setPluginEnabled(false) has no matching
    // branch for Failed.
    manager.setPluginEnabled(id, false);
    QVERIFY_NO_SIGNAL(spy, "loadedPluginsChanged");
    spy.clearAllSignals();

    // Reload: re-inspection of the same bogus path fails identically; exactly one
    // epilogue run despite the failure.
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Reload inspection failed"));
    manager.reloadPlugin(id);
    verifyExpectedLogMessage();
    QVERIFY_SIGNAL_COUNT(spy, "loadedPluginsChanged", 1);
    QVERIFY_NO_SIGNAL(spy, "replayExtensionChanged");
    QCOMPARE(manager._recordStore.records().first().manifest.id, id);
}

void QGCPluginManagerTest::_replayVideoAllowsFullScreen_test()
{
    QGCPluginManager* const manager = QGCPluginManager::instance();
    VideoManager* const videoManager = VideoManager::instance();
    StubReplayExtension extension;
    QGCReplayExtension* const previousExtension = manager->_replayExtension;
    manager->_replayExtension = &extension;
    const auto restore = qScopeGuard([manager, videoManager, previousExtension] {
        videoManager->setFullScreen(false);
        manager->_replayExtension = previousExtension;
    });

    // There is no live video and no connected vehicle, so only the replay video can allow full screen
    extension.active = true;
    videoManager->setFullScreen(true);
    QVERIFY(!videoManager->fullScreen());

    extension.video = true;
    videoManager->setFullScreen(true);
    QVERIFY(videoManager->fullScreen());
}

void QGCPluginManagerTest::_notifyEpilogueOwnsReplayExtension_test()
{
    // Two Active records, both declaring a replay extension via a real plugin
    // instance — _recalcReplayExtension() is the only writer of _replayExtension
    // now (Pillar 2), and must pick in _records list order: first provider wins.
    QGCPluginManager manager;
    manager._recordStore.records() = {
        activeReplayProviderFixture(QStringLiteral("org.test.replayfirst"), &manager),
        activeReplayProviderFixture(QStringLiteral("org.test.replaysecond"), &manager),
    };
    QGCReplayExtension* const firstExt = manager._recordStore.records()[0].plugin->replayExtension();
    QGCReplayExtension* const secondExt = manager._recordStore.records()[1].plugin->replayExtension();

    MultiSignalSpy spy;
    QVERIFY(spy.init(&manager, {"replayExtensionChanged"}));

    // First recalc: nothing registered yet, list order picks index 0.
    manager._notifyRecordsChanged();
    QCOMPARE(manager.replayExtension(), firstExt);
    QVERIFY_SIGNAL_COUNT(spy, "replayExtensionChanged", 1);
    spy.clearAllSignals();

    // Idempotent: re-running with the same records is a no-op, no re-emit.
    manager._notifyRecordsChanged();
    QCOMPARE(manager.replayExtension(), firstExt);
    QVERIFY_NO_SIGNAL(spy, "replayExtensionChanged");

    // Deactivating the first provider (list order still [first, second], but
    // first no longer qualifies — _deactivateRecord() always nulls record.plugin,
    // which is what _recalcReplayExtension() actually keys on) hands ownership to
    // the second — exactly one emission. This pins the recalc's own selection and
    // idempotence directly; it does not drive setPluginEnabled()/reloadPlugin(),
    // so it does not reproduce the specific double-emit the review found in
    // _activateRecord() — that path needs a real loadable-plugin fixture to cover
    // end-to-end (see TestPlugin/), left for a follow-up rather than U1.
    manager._recordStore.records()[0].state = PluginState::Disabled;
    manager._recordStore.records()[0].plugin = nullptr;
    manager._notifyRecordsChanged();
    QCOMPARE(manager.replayExtension(), secondExt);
    QVERIFY_SIGNAL_COUNT(spy, "replayExtensionChanged", 1);
}

void QGCPluginManagerTest::_lateActivationResolvesPluginQml_test()
{
    // The regression guard for "enable a plugin without restarting and its QML
    // renders blank, silently". Every other test here activates plugins with no QML
    // engine in the process, which is exactly why none of them ever saw this.
    //
    // Pre-fix this fails with "File name case mismatch", a message Qt only produces
    // on macOS and Windows — the stale directory listing itself is platform-neutral,
    // but do not assume this slot has been seen to fail anywhere else.
    QQmlEngine engine;
    engine.addImportPath(QStringLiteral("qrc:/qml"));  // what createQmlApplicationEngine() does

    // Host startup: loading QML out of qrc:/qml makes the engine enumerate that
    // directory, and the type loader caches the listing. Anything registered into it
    // afterwards is invisible to the engine unless the cache is invalidated — even
    // though QFile::exists() finds it.
    QQmlComponent hostComponent(&engine, QUrl(QStringLiteral("qrc:/qml/PluginActivationHostProbe.qml")));
    QVERIFY2(hostComponent.isReady(), qPrintable(hostComponent.errorString()));
    QScopedPointer<QObject> hostObject(hostComponent.create());
    QVERIFY(hostObject);

    QGCPluginManager manager;
    manager.setQmlEngine(&engine);

    // Resolve the panel from inside the contribution signal, because that is when the
    // QML side does it: the Repeater/Loader bound to flyViewPanelItems fetches the new
    // url synchronously within this emission. An invalidation that ran after
    // _addContributions() would still pass a check made after activation returns.
    bool signalled = false;
    bool resolvedDuringEmit = false;
    QString resolveError;
    const QMetaObject::Connection connection = QObject::connect(&manager, &QGCPluginManager::flyViewPanelItemsChanged, &manager, [&]() {
        signalled = true;
        QQmlComponent panel(&engine, QUrl(manager.flyViewPanelItems().constFirst().toMap()[QStringLiteral("panelUrl")].toString()));
        resolvedDuringEmit = panel.isReady();
        resolveError = panel.errorString();
    });

    // Positive control: the whole test is only meaningful if the fixture's resources
    // are registered *after* the engine enumerated the directory above. If some
    // earlier slot ever loads the fixture first, the cache is never stale and this
    // test would pass for the wrong reason, silently and forever.
    QVERIFY2(!QFile::exists(QStringLiteral(":/qml/TestPluginFixturePanel.qml")), "fixture resources were already registered — this test no longer reproduces late registration");

    PluginLoadInfo record = QGCPluginLoader::inspect(testPluginFixturePath());
    QCOMPARE(record.state, PluginState::Discovered);
    QCOMPARE(record.contributions.flyViewPanelItem[QStringLiteral("panelUrl")].toString(), QStringLiteral("qrc:/qml/TestPluginFixturePanel.qml"));

    manager._activateRecord(record);
    // The other half of the control: activation dlopened the library, so the file is
    // there now. The bug is that the engine cannot see it, not that it is missing.
    QVERIFY(QFile::exists(QStringLiteral(":/qml/TestPluginFixturePanel.qml")));
    // Load-bearing, not tidiness: the manager's destructor clears the panel list and
    // then re-emits, and the handler would call constFirst() on an empty list.
    QObject::disconnect(connection);
    QCOMPARE(record.state, PluginState::Active);

    QVERIFY(signalled);
    QVERIFY2(resolvedDuringEmit, qPrintable(QStringLiteral("plugin QML did not resolve on activation: %1").arg(resolveError)));

    // Invalidating the cache must not cost the host the QML it already has running:
    // a live object's bindings have to keep re-evaluating.
    hostObject->setProperty("scale2", 7.0);
    QCOMPARE(hostObject->property("derived").toDouble(), 14.0);

    delete record.plugin;
}

// The slots below load the real fixture dylib, so they must stay *after*
// _lateActivationResolvesPluginQml_test: that test's positive control asserts the
// fixture's resources are not yet registered, and loading it earlier in the run
// would make it pass for the wrong reason.

void QGCPluginManagerTest::_teardownInvertsActivation_test()
{
    QQmlEngine engine;
    engine.addImportPath(QStringLiteral("qrc:/qml"));

    QGCPluginManager manager;
    manager.setQmlEngine(&engine);

    PluginLoadInfo record = QGCPluginLoader::inspect(testPluginFixturePath());
    QCOMPARE(record.state, PluginState::Discovered);
    manager._activateRecord(record);
    QCOMPARE(record.state, PluginState::Active);
    QCOMPARE(manager.flyViewPanelItems().size(), 1);

    QPointer<QGCPlugin> plugin(record.plugin);
    QVERIFY(!plugin.isNull());

    // Read the ordering from inside the contribution signal, because that is where it
    // matters: the QML side services this emission synchronously, so anything it does
    // in response happens while the teardown is only part-way through. A teardown that
    // destroys the plugin first would hand QML a departing panel backed by a dead
    // object — which an end-state assertion made after the call cannot see.
    bool signalled = false;
    bool pluginAliveWhenContributionsLeft = false;
    bool listEmptyWhenSignalled = false;
    const QMetaObject::Connection connection = QObject::connect(&manager, &QGCPluginManager::flyViewPanelItemsChanged, &manager, [&]() {
        signalled = true;
        pluginAliveWhenContributionsLeft = !plugin.isNull();
        listEmptyWhenSignalled = manager.flyViewPanelItems().isEmpty();
    });

    manager._deactivateRecord(record);
    QObject::disconnect(connection);

    QVERIFY(signalled);
    QVERIFY2(pluginAliveWhenContributionsLeft, "the plugin instance was destroyed before its contributions were withdrawn");
    QVERIFY2(listEmptyWhenSignalled, "the contribution signal was emitted before the item was actually removed");

    // Every activation step has an inverse that ran
    QVERIFY2(plugin.isNull(), "teardown left the plugin instance alive");
    QVERIFY(record.plugin == nullptr);
    QCOMPARE(record.state, PluginState::Disabled);
    QVERIFY(manager.toolMenuItems().isEmpty());
    QVERIFY(manager.flyViewPanelItems().isEmpty());
    QVERIFY(manager.planViewPanelItems().isEmpty());

    // A second activation is clean: a fresh instance, exactly one of each
    // contribution (not two), and QML that still resolves — the teardown left the
    // engine's component cache alone, and activation's own clear covers the rest.
    manager._activateRecord(record);
    QCOMPARE(record.state, PluginState::Active);
    QVERIFY(record.plugin != nullptr);
    QCOMPARE(manager.flyViewPanelItems().size(), 1);
    QQmlComponent panel(&engine, QUrl(manager.flyViewPanelItems().constFirst().toMap()[QStringLiteral("panelUrl")].toString()));
    QVERIFY2(panel.isReady(), qPrintable(panel.errorString()));

    manager._deactivateRecord(record);
}

void QGCPluginManagerTest::_shutdownMatchesDisableEndState_test()
{
    PluginLoadInfo probe = QGCPluginLoader::inspect(testPluginFixturePath());
    QCOMPARE(probe.state, PluginState::Discovered);
    const QString id = probe.manifest.id;
    QVERIFY(!id.isEmpty());
    pluginSettings()->registerPlugin(id, probe.manifest.name, true);

    // The user-initiated path: setPluginEnabled(id, false) on an active plugin.
    QGCPluginManager disabling;
    PluginLoadInfo disableRecord = QGCPluginLoader::inspect(testPluginFixturePath());
    disabling._activateRecord(disableRecord);
    QCOMPARE(disableRecord.state, PluginState::Active);
    disabling._recordStore.records() = {disableRecord};
    QPointer<QGCPlugin> disabledPlugin(disableRecord.plugin);
    disabling.setPluginEnabled(id, false);

    // The application-shutdown path, on an identical starting state — plus a second
    // active record, so the per-record loop is exercised rather than a single one.
    QGCPluginManager shuttingDown;
    PluginLoadInfo shutdownRecord = QGCPluginLoader::inspect(testPluginFixturePath());
    shuttingDown._activateRecord(shutdownRecord);
    QCOMPARE(shutdownRecord.state, PluginState::Active);
    shuttingDown._recordStore.records() = {
        shutdownRecord,
        activeReplayProviderFixture(QStringLiteral("org.test.shutdownreplay"), &shuttingDown),
    };
    QPointer<QGCPlugin> shutdownPlugin(shutdownRecord.plugin);
    QPointer<QGCPlugin> secondPlugin(shuttingDown._recordStore.records()[1].plugin);
    shuttingDown._notifyRecordsChanged();
    QVERIFY(shuttingDown.replayExtension() != nullptr);

    // Shutdown has to obey the same ordering a disable does, and an end-state check
    // after cleanup() returns cannot see it: read it from inside the emission.
    bool shutdownSignalled = false;
    bool pluginAliveWhenContributionsLeft = false;
    const QMetaObject::Connection shutdownConnection = QObject::connect(&shuttingDown, &QGCPluginManager::flyViewPanelItemsChanged, &shuttingDown, [&]() {
        // First emission only. _removeContributionsForPlugin() emits all three
        // signals unconditionally, so the *second* record's teardown re-enters
        // this handler — by which point the first plugin is legitimately gone,
        // and a last-write-wins reading would report that as the failure.
        if (shutdownSignalled) {
            return;
        }
        shutdownSignalled = true;
        pluginAliveWhenContributionsLeft = !shutdownPlugin.isNull();
    });
    shuttingDown.cleanup();
    QObject::disconnect(shutdownConnection);

    QVERIFY(shutdownSignalled);
    QVERIFY2(pluginAliveWhenContributionsLeft, "shutdown destroyed the plugin before withdrawing its contributions");
    QVERIFY2(disabledPlugin.isNull(), "disable left the plugin instance alive");
    QVERIFY2(shutdownPlugin.isNull(), "shutdown left the plugin instance alive");
    QVERIFY2(secondPlugin.isNull(), "shutdown tore down only the first active record");
    QVERIFY2(shuttingDown.replayExtension() == nullptr, "shutdown left a pointer into a destroyed plugin");
    QCOMPARE(disabling.toolMenuItems(), shuttingDown.toolMenuItems());
    QCOMPARE(disabling.flyViewPanelItems(), shuttingDown.flyViewPanelItems());
    QCOMPARE(disabling.planViewPanelItems(), shuttingDown.planViewPanelItems());
    QVERIFY(disabling.flyViewPanelItems().isEmpty());
    QCOMPARE(disabling.replayExtension(), shuttingDown.replayExtension());
    QCOMPARE(disabling.hasLoggingController(), shuttingDown.hasLoggingController());

    // The one deliberate difference: shutdown drops the records, a disable keeps its
    // record so the plugin stays listed (and re-enablable) on the settings page.
    QCOMPARE(disabling._recordStore.records().size(), 1);
    QCOMPARE(disabling._recordStore.records().first().state, PluginState::Disabled);
    QVERIFY(disabling._recordStore.records().first().plugin == nullptr);
    QVERIFY(shuttingDown._recordStore.records().isEmpty());
}

void QGCPluginManagerTest::_teardownDropsDerivedPointers_test()
{
    // The host's derived state points *into* the plugin, so teardown has to drop it
    // itself rather than leave it to the caller's epilogue. reloadPlugin() and
    // installPlugin() dlopen and activate a whole new build between the two, and the
    // contribution signals let QML read replayExtension in that window — so a stale
    // pointer here is a read of a destroyed object, not merely an out-of-date list.
    const QString id = QStringLiteral("org.test.derivedpointers");

    QGCPluginManager manager;
    manager._recordStore.records() = {activeReplayProviderFixture(id, &manager)};
    manager._recordStore.records().first().contributions.controlsTelemetryLogging = true;
    manager._notifyRecordsChanged();
    QVERIFY(manager.replayExtension() != nullptr);
    QVERIFY(manager.hasLoggingController());

    // No _notifyRecordsChanged() afterwards: this is the state teardown itself must
    // leave behind, measured before any caller epilogue can paper over it.
    manager._deactivateRecord(manager._recordStore.records().first());

    QVERIFY2(manager.replayExtension() == nullptr, "teardown left _replayExtension pointing into the destroyed plugin");
    QVERIFY2(!manager.hasLoggingController(), "teardown left the telemetry-logging claim of a torn-down plugin standing");
}

void QGCPluginManagerTest::_activeReloadEmitsEpilogueOnce_test()
{
    PluginLoadInfo record = QGCPluginLoader::inspect(testPluginFixturePath());
    QCOMPARE(record.state, PluginState::Discovered);
    const QString id = record.manifest.id;
    pluginSettings()->registerPlugin(id, record.manifest.name, true);
    // Explicit, not the registration default: the enabled Fact persists in QSettings,
    // and an earlier slot (or an earlier run of this binary) disables this same id.
    pluginSettings()->pluginEnabledFact(id)->setRawValue(true);

    QGCPluginManager manager;
    manager._activateRecord(record);
    QCOMPARE(record.state, PluginState::Active);
    manager._recordStore.records() = {record};

    MultiSignalSpy spy;
    QVERIFY(spy.init(&manager, {"loadedPluginsChanged"}));

    // Teardown leaves the epilogue to its caller, exactly as activation does, so a
    // reload of a *running* plugin runs it once — not once for the deactivation and
    // again at the end.
    manager.reloadPlugin(id);
    QVERIFY_SIGNAL_COUNT(spy, "loadedPluginsChanged", 1);
    QCOMPARE(manager._recordStore.records().size(), 1);
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Active);
    QCOMPARE(manager.flyViewPanelItems().size(), 1);
}

void QGCPluginManagerTest::_inPlaceUpgradeMarksStaleImage_test()
{
    const QString dylibPath = tempPath(QStringLiteral("libinplace.dylib"));
    QVERIFY(QFile::copy(testPluginFixturePath(), dylibPath));

    QGCPluginManager manager;
    PluginLoadInfo record = QGCPluginLoader::inspect(dylibPath);
    QCOMPARE(record.state, PluginState::Discovered);
    manager._activateRecord(record);
    QCOMPARE(record.state, PluginState::Active);
    QVERIFY2(!record.staleImage, "the first activation of a path cannot be stale");
    const QString firstMarker = record.buildMarker;
    QVERIFY(!firstMarker.isEmpty());

    // Negative control: an ordinary disable/re-enable also re-uses the mapped image,
    // and must not be reported — the file did not change, so the build running is the
    // build on disk.
    manager._deactivateRecord(record);
    manager._activateRecord(record);
    QCOMPARE(record.state, PluginState::Active);
    QVERIFY2(!record.staleImage, "an unchanged binary must not be reported as stale");
    QCOMPARE(manager._statusText(record), QStringLiteral("Active"));
    manager._deactivateRecord(record);

    // The in-place upgrade: same path, a different build's bytes. Setting the
    // modification time explicitly keeps filesystem timestamp resolution out of it.
#if defined(Q_OS_WIN)
    // Windows refuses to delete or overwrite a mapped DLL but lets it be renamed, which
    // frees the path the same way. The renamed DLL stays mapped until the process exits,
    // so the temp dir cannot be removed.
    QVERIFY(QFile::rename(dylibPath, dylibPath + QStringLiteral(".mapped")));
    ignoreLogMessage("default", QtWarningMsg, QRegularExpression(QStringLiteral("QTemporaryDir: Unable to remove")));
#else
    QVERIFY(QFile::remove(dylibPath));
#endif
    QVERIFY(QFile::copy(testPluginFixtureV2Path(), dylibPath));
    QFile upgradedFile(dylibPath);
    QVERIFY(upgradedFile.open(QIODevice::ReadWrite));
    QVERIFY(upgradedFile.setFileTime(QDateTime::currentDateTime().addSecs(-3600), QFileDevice::FileModificationTime));
    upgradedFile.close();

    PluginLoadInfo upgraded = QGCPluginLoader::inspect(dylibPath);
    QCOMPARE(upgraded.state, PluginState::Discovered);
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("keeps executing"));
    manager._activateRecord(upgraded);
    verifyExpectedLogMessage();
    QCOMPARE(upgraded.state, PluginState::Active);
    QVERIFY2(upgraded.staleImage, "a binary replaced under a mapped image must be reported as stale");
    QVERIFY2(manager._statusText(upgraded).contains(QStringLiteral("restart")), qPrintable(manager._statusText(upgraded)));

    // Why the warning is warranted, measured rather than assumed: the marker read back
    // from the mapped image is still the first build's (see also
    // PluginLoaderGateTest::_inPlaceUpgradeChangesBuildMarker_test).
    QCOMPARE(upgraded.buildMarker, firstMarker);

    manager._deactivateRecord(upgraded);
}

void QGCPluginManagerTest::_userDirPluginNeedsApprovalFirstSight_test()
{
    const QString id = QStringLiteral("org.test.userdirnew");
    const QString packageDir = _writePackage(PluginInstaller::userPluginsDir(), id, QStringLiteral("qml"));
    QVERIFY(!packageDir.isEmpty());

    QGCPluginManager manager;
    manager._processInspected({QGCPluginLoader::inspectPackage(packageDir)});

    // Enabled by default — it is the consent gate, not the enabled Fact, that blocks it
    QVERIFY(pluginSettings()->isPluginEnabled(id));
    QCOMPARE(manager._recordStore.records().size(), 1);
    QCOMPARE(manager._recordStore.records().first().state, PluginState::NeedsApproval);
    QVERIFY(manager._recordStore.records().first().plugin == nullptr);
    QVERIFY(manager.loadedPlugins().isEmpty());
    QVERIFY(pluginSettings()->approvedPluginDigest(id).isEmpty());
}

void QGCPluginManagerTest::_approvalActivatesAndPersists_test()
{
    const QString id = QStringLiteral("org.test.userdirapprove");
    const QString packageDir = _writePackage(PluginInstaller::userPluginsDir(), id, QStringLiteral("qml"));
    QVERIFY(!packageDir.isEmpty());

    QGCPluginManager manager;
    manager._processInspected({QGCPluginLoader::inspectPackage(packageDir)});
    QCOMPARE(manager._recordStore.records().first().state, PluginState::NeedsApproval);

    // Approval records the consent digest and activates (qml tier: trivially)
    manager.approvePlugin(id);
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Active);
    QVERIFY(!pluginSettings()->approvedPluginDigest(id).isEmpty());

    // "Restart": a fresh manager scanning unchanged content activates without re-prompting
    QGCPluginManager restarted;
    restarted._processInspected({QGCPluginLoader::inspectPackage(packageDir)});
    QCOMPARE(restarted._recordStore.records().first().state, PluginState::Active);

    // Removal revokes consent — identical content arriving later starts unapproved
    QVERIFY2(restarted.removePlugin(id).isEmpty(), "removePlugin failed");
    QVERIFY(pluginSettings()->approvedPluginDigest(id).isEmpty());
}

void QGCPluginManagerTest::_changedContentReprompts_test()
{
    const QString id = QStringLiteral("org.test.userdirchanged");
    QString packageDir = _writePackage(PluginInstaller::userPluginsDir(), id, QStringLiteral("qml"));
    QVERIFY(!packageDir.isEmpty());

    QGCPluginManager manager;
    manager._processInspected({QGCPluginLoader::inspectPackage(packageDir)});
    manager.approvePlugin(id);
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Active);

    // The manifest changes on disk after approval: the recorded digest no longer vouches
    packageDir = _writePackage(PluginInstaller::userPluginsDir(), id, QStringLiteral("qml"), QStringLiteral("Changed content"));
    QVERIFY(!packageDir.isEmpty());

    QGCPluginManager restarted;
    restarted._processInspected({QGCPluginLoader::inspectPackage(packageDir)});
    QCOMPARE(restarted._recordStore.records().first().state, PluginState::NeedsApproval);
    QVERIFY2(restarted._recordStore.records().first().errorString.contains(QStringLiteral("changed")), qPrintable(restarted._recordStore.records().first().errorString));
}

void QGCPluginManagerTest::_bundleDirPluginTrusted_test()
{
    const QString id = QStringLiteral("org.test.bundledir");
    const QString packageDir = _writePackage(tempPath(QStringLiteral("bundle-plugins")), id, QStringLiteral("qml"));
    QVERIFY(!packageDir.isEmpty());

    // Trusted class: activates on first sight, and no consent digest is ever recorded
    QGCPluginManager manager;
    manager._processInspected({QGCPluginLoader::inspectPackage(packageDir)});
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Active);
    QVERIFY(pluginSettings()->approvedPluginDigest(id).isEmpty());
}

QString QGCPluginManagerTest::_writePackageZip(const QString& id, const QString& version, int qmlApiVersion)
{
    QJsonObject json;
    json[QStringLiteral("id")] = id;
    json[QStringLiteral("name")] = QStringLiteral("Test Package");
    json[QStringLiteral("version")] = version;
    json[QStringLiteral("vendor")] = QStringLiteral("Test Org");
    json[QStringLiteral("description")] = QStringLiteral("Manager fixture");
    json[QStringLiteral("tier")] = QStringLiteral("qml");
    QJsonObject hostVersion;
    hostVersion[QStringLiteral("min")] = QStringLiteral("5.0");
    hostVersion[QStringLiteral("max")] = QString();
    json[QStringLiteral("hostVersion")] = hostVersion;
    json[QStringLiteral("contributes")] = QJsonObject();
    if (qmlApiVersion != 0) {
        json[QStringLiteral("qmlApiVersion")] = qmlApiVersion;
    }

    const QByteArray archive = storedZipArchive({{QStringLiteral("qgcplugin.json"), QJsonDocument(json).toJson()}});
    const QString zipPath = tempPath(QStringLiteral("%1-%2.qgcplugin").arg(id, version));
    QFile file(zipPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(archive) != archive.size()) {
        return QString();
    }
    return zipPath;
}

void QGCPluginManagerTest::_stagedUpdateActivatesWithoutPrompt_test()
{
    const QString id = QStringLiteral("org.test.stagedconsent");
    const QString v1Zip = _writePackageZip(id, QStringLiteral("1.0.0"));
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());

    // A fresh install still installs and activates at once
    QGCPluginManager manager;
    QCOMPARE(manager.installPlugin(v1Zip), QString());
    QVERIFY(manager._recordStore.find(id));
    QCOMPARE(manager._recordStore.find(id)->state, PluginState::Active);
    const QString v1Digest = pluginSettings()->approvedPluginDigest(id);
    QVERIFY(!v1Digest.isEmpty());

    // Staging changes nothing in this run: v1 stays active and stays the approved content
    QCOMPARE(manager.stagePluginUpdate(id, v2Zip), QString());
    QCOMPARE(manager._recordStore.find(id)->manifest.version, QVersionNumber(1, 0, 0));
    QCOMPARE(manager._recordStore.find(id)->state, PluginState::Active);
    QCOMPARE(pluginSettings()->approvedPluginDigest(id), v1Digest);
    const QString stagedDigest = pluginSettings()->stagedPluginDigest(id);
    QVERIFY(!stagedDigest.isEmpty());
    QVERIFY(stagedDigest != v1Digest);

    // Next start: the update is moved in before the scan and runs with no prompt
    // Scan only the user dir: off macOS the app dir holds the build's plugins, two of them sharing an id
    QGCPluginManager restarted;
    restarted._loadPluginsFrom({PluginInstaller::userPluginsDir()});
    const PluginLoadInfo* record = restarted._recordStore.find(id);
    QVERIFY(record);
    QCOMPARE(record->manifest.version, QVersionNumber(2, 0, 0));
    QCOMPARE(record->state, PluginState::Active);
    QVERIFY(record->updateError.isEmpty());
    QVERIFY(pluginSettings()->stagedPluginDigest(id).isEmpty());
    QCOMPARE(pluginSettings()->approvedPluginDigest(id), stagedDigest);
}

void QGCPluginManagerTest::_installReplacesRenamedFolder_test()
{
    // A hand-dropped package in a folder not named after its id. The install goes to the folder
    // the id names, and the old one must not win the id back at the next start.
    const QString id = QStringLiteral("org.test.renamedfolder");
    const QString userDir = PluginInstaller::userPluginsDir();
    const QString oldDir = _writePackageAs(userDir, QStringLiteral("a-renamed"), id);
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"));
    QVERIFY(!oldDir.isEmpty() && !v2Zip.isEmpty());

    QGCPluginManager manager;
    manager._loadPluginsFrom({userDir});
    QVERIFY(manager._recordStore.find(id));
    QCOMPARE(manager.installPlugin(v2Zip), QString());
    QVERIFY(!QFileInfo::exists(oldDir));
    // Installing again replaces the package in place and keeps it
    QCOMPARE(manager.installPlugin(v2Zip), QString());

    QGCPluginManager restarted;
    restarted._loadPluginsFrom({userDir});
    QCOMPARE(restarted._recordStore.records().size(), 1);
    QCOMPARE(restarted._recordStore.records().first().manifest.version, QVersionNumber(2, 0, 0));
    QCOMPARE(restarted._recordStore.records().first().state, PluginState::Active);
}

void QGCPluginManagerTest::_installListsOldCopyItCannotDelete_test()
{
    const QString id = QStringLiteral("org.test.stuckfolder");
    const QString userDir = PluginInstaller::userPluginsDir();
    const QString stuckDir = _writePackageAs(userDir, QStringLiteral("a-stuck"), id);
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"));
    QVERIFY(!stuckDir.isEmpty() && !v2Zip.isEmpty());

    QGCPluginManager manager;
    manager._loadPluginsFrom({userDir});
    // A file where a removed package is moved to makes every removal fail, and no install
    QFile notAFolder(QDir(userDir).filePath(QStringLiteral(".removing")));
    (void) QDir(notAFolder.fileName()).removeRecursively();
    QVERIFY(notAFolder.open(QIODevice::WriteOnly));
    notAFolder.close();
    const auto removeFile = qScopeGuard([&notAFolder] { (void) notAFolder.remove(); });

    // The install worked, and the old copy shows as the duplicate it will be at the next start
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("could not remove"));
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("duplicate plugin id"));
    QCOMPARE(manager.installPlugin(v2Zip), QString());
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();
    QCOMPARE(manager._recordStore.find(id)->manifest.version, QVersionNumber(2, 0, 0));
    QCOMPARE(manager._recordStore.find(id)->state, PluginState::Active);
    QCOMPARE(manager._recordStore.records().size(), 2);
    QCOMPARE(manager._recordStore.records().last().state, PluginState::Failed);
    QCOMPARE(manager._recordStore.records().last().packageDir, stuckDir);
}

void QGCPluginManagerTest::_installThatCannotLoadKeepsRenamedFolder_test()
{
    const QString id = QStringLiteral("org.test.renamedkept");
    const QString userDir = PluginInstaller::userPluginsDir();
    const QString oldDir = _writePackageAs(userDir, QStringLiteral("a-kept"), id);
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"), QGCPluginQmlApiLevel + 1);
    QVERIFY(!oldDir.isEmpty() && !v2Zip.isEmpty());

    QGCPluginManager manager;
    manager._loadPluginsFrom({userDir});
    QVERIFY(manager._recordStore.find(id));
    const PluginState stateBefore = manager._recordStore.find(id)->state;

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("the new package cannot load"));
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Install failed"));
    QVERIFY(!manager.installPlugin(v2Zip).isEmpty());
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();
    QVERIFY(QFileInfo::exists(oldDir));
    QCOMPARE(manager._recordStore.find(id)->packageDir, oldDir);
    QCOMPARE(manager._recordStore.find(id)->state, stateBefore);
}

void QGCPluginManagerTest::_installThatCannotLoadKeepsBundledPlugin_test()
{
    const QString id = QStringLiteral("org.test.bundledkept");
    const QString bundleDir = tempPath(QStringLiteral("bundle-kept"));
    const QString packageDir = _writePackage(bundleDir, id, QStringLiteral("qml"));
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"), QGCPluginQmlApiLevel + 1);
    QVERIFY(!packageDir.isEmpty() && !v2Zip.isEmpty());

    QGCPluginManager manager;
    manager._loadPluginsFrom({bundleDir});
    QVERIFY(manager._recordStore.find(id));
    QCOMPARE(manager._recordStore.find(id)->state, PluginState::Active);

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("the new package cannot load"));
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Install failed"));
    QVERIFY(!manager.installPlugin(v2Zip).isEmpty());
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();
    QCOMPARE(manager._recordStore.find(id)->packageDir, packageDir);
    QCOMPARE(manager._recordStore.find(id)->state, PluginState::Active);
}

void QGCPluginManagerTest::_stageForOtherIdRefused_test()
{
    // Consent to update one plugin must not stage, or approve, another installed one
    const QString id = QStringLiteral("org.test.stagetarget");
    const QString otherId = QStringLiteral("org.test.stageother");
    const QString targetZip = _writePackageZip(id, QStringLiteral("1.0.0"));
    const QString otherZip = _writePackageZip(otherId, QStringLiteral("1.0.0"));
    const QString otherV2Zip = _writePackageZip(otherId, QStringLiteral("2.0.0"));
    QVERIFY(!targetZip.isEmpty() && !otherZip.isEmpty() && !otherV2Zip.isEmpty());

    QGCPluginManager manager;
    QCOMPARE(manager.installPlugin(targetZip), QString());
    QCOMPARE(manager.installPlugin(otherZip), QString());
    const QString otherApproved = pluginSettings()->approvedPluginDigest(otherId);

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("package declares id"));
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Staging failed"));
    QVERIFY(!manager.stagePluginUpdate(id, otherV2Zip).isEmpty());
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();
    QVERIFY(pluginSettings()->stagedPluginDigest(id).isEmpty());
    QVERIFY(pluginSettings()->stagedPluginDigest(otherId).isEmpty());

    QGCPluginManager restarted;
    restarted._loadPluginsFrom({PluginInstaller::userPluginsDir()});
    QVERIFY(restarted._recordStore.find(otherId));
    QCOMPARE(restarted._recordStore.find(otherId)->manifest.version, QVersionNumber(1, 0, 0));
    QCOMPARE(pluginSettings()->approvedPluginDigest(otherId), otherApproved);
}

void QGCPluginManagerTest::_editedStagedUpdatePrompts_test()
{
    const QString id = QStringLiteral("org.test.stagededited");
    const QString v1Zip = _writePackageZip(id, QStringLiteral("1.0.0"));
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());

    QGCPluginManager manager;
    QCOMPARE(manager.installPlugin(v1Zip), QString());
    QCOMPARE(manager.stagePluginUpdate(id, v2Zip), QString());

    // The staged files change by hand after the user approved them
    QFile pendingManifest(QDir(PluginInstaller::pendingUpdateDir(id)).filePath(QStringLiteral("qgcplugin.json")));
    QVERIFY(pendingManifest.open(QIODevice::ReadOnly));
    QJsonObject edited = QJsonDocument::fromJson(pendingManifest.readAll()).object();
    pendingManifest.close();
    edited[QStringLiteral("description")] = QStringLiteral("Edited while staged");
    QVERIFY(pendingManifest.open(QIODevice::WriteOnly | QIODevice::Truncate));
    pendingManifest.write(QJsonDocument(edited).toJson());
    pendingManifest.close();

    QGCPluginManager restarted;
    restarted._loadPluginsFrom({PluginInstaller::userPluginsDir()});
    const PluginLoadInfo* record = restarted._recordStore.find(id);
    QVERIFY(record);
    QCOMPARE(record->manifest.version, QVersionNumber(2, 0, 0));
    QCOMPARE(record->state, PluginState::NeedsApproval);
    QVERIFY2(record->errorString.contains(QStringLiteral("changed")), qPrintable(record->errorString));
}

void QGCPluginManagerTest::_failedUpdateKeepsOldActive_test()
{
    const QString id = QStringLiteral("org.test.stagedfails");
    const QString v1Zip = _writePackageZip(id, QStringLiteral("1.0.0"));
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());

    QGCPluginManager manager;
    QCOMPARE(manager.installPlugin(v1Zip), QString());
    const QString v1Digest = pluginSettings()->approvedPluginDigest(id);
    QCOMPARE(manager.stagePluginUpdate(id, v2Zip), QString());

    QFile pendingManifest(QDir(PluginInstaller::pendingUpdateDir(id)).filePath(QStringLiteral("qgcplugin.json")));
    QVERIFY(pendingManifest.open(QIODevice::WriteOnly | QIODevice::Truncate));
    pendingManifest.write("{ not json");
    pendingManifest.close();

    QGCPluginManager restarted;
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("not applied"));
    restarted._loadPluginsFrom({PluginInstaller::userPluginsDir()});
    verifyExpectedLogMessage();

    // The old version runs, approved as before, and its row says the update failed
    const PluginLoadInfo* record = restarted._recordStore.find(id);
    QVERIFY(record);
    QCOMPARE(record->manifest.version, QVersionNumber(1, 0, 0));
    QCOMPARE(record->state, PluginState::Active);
    QVERIFY(!record->updateError.isEmpty());
    QCOMPARE(pluginSettings()->approvedPluginDigest(id), v1Digest);
    QVERIFY(pluginSettings()->stagedPluginDigest(id).isEmpty());

    bool foundRow = false;
    for (const QVariant& item : restarted.knownPlugins()) {
        const QVariantMap row = item.toMap();
        if (row[QStringLiteral("id")].toString() == id) {
            foundRow = true;
            QVERIFY2(row[QStringLiteral("statusText")].toString().contains(QStringLiteral("update failed")), qPrintable(row[QStringLiteral("statusText")].toString()));
            QCOMPARE(row[QStringLiteral("updateError")].toString(), record->updateError);
        }
    }
    QVERIFY(foundRow);
}

void QGCPluginManagerTest::_delayedUpdateActivatesWithoutPrompt_test()
{
    if (const QString reason = PackageMoveBlocker::unsupportedReason(); !reason.isEmpty()) {
        QSKIP(qPrintable(reason));
    }

    const QString id = QStringLiteral("org.test.stageddelayed");
    const QString v1Zip = _writePackageZip(id, QStringLiteral("1.0.0"));
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());

    QGCPluginManager manager;
    QCOMPARE(manager.installPlugin(v1Zip), QString());
    const QString v1Digest = pluginSettings()->approvedPluginDigest(id);
    QCOMPARE(manager.stagePluginUpdate(id, v2Zip), QString());
    const QString stagedDigest = pluginSettings()->stagedPluginDigest(id);
    QVERIFY(!stagedDigest.isEmpty());

    // The first start cannot move the update into place: the old version runs, and the
    // staged copy and its consent wait for the next start
    {
        PackageMoveBlocker blocker(PluginInstaller::pendingUpdateDir(id));
        QVERIFY(blocker.isBlocking());

        QGCPluginManager blocked;
        expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("not applied.*kept for the next start"));
        blocked._loadPluginsFrom({PluginInstaller::userPluginsDir()});
        verifyExpectedLogMessage();

        const PluginLoadInfo* record = blocked._recordStore.find(id);
        QVERIFY(record);
        QCOMPARE(record->manifest.version, QVersionNumber(1, 0, 0));
        QCOMPARE(record->state, PluginState::Active);
        QVERIFY(!record->updateError.isEmpty());
        QCOMPARE(pluginSettings()->approvedPluginDigest(id), v1Digest);
        QCOMPARE(pluginSettings()->stagedPluginDigest(id), stagedDigest);

        bool foundRow = false;
        for (const QVariant& item : blocked.knownPlugins()) {
            const QVariantMap row = item.toMap();
            if (row[QStringLiteral("id")].toString() == id) {
                foundRow = true;
                QVERIFY(row[QStringLiteral("updateStaged")].toBool());
                QVERIFY2(row[QStringLiteral("statusText")].toString().contains(QStringLiteral("update failed")), qPrintable(row[QStringLiteral("statusText")].toString()));
            }
        }
        QVERIFY(foundRow);
    }

    // The next start moves it in, and the consent given at staging still covers it
    QGCPluginManager restarted;
    restarted._loadPluginsFrom({PluginInstaller::userPluginsDir()});
    const PluginLoadInfo* record = restarted._recordStore.find(id);
    QVERIFY(record);
    QCOMPARE(record->manifest.version, QVersionNumber(2, 0, 0));
    QCOMPARE(record->state, PluginState::Active);
    QVERIFY(record->updateError.isEmpty());
    QVERIFY(pluginSettings()->stagedPluginDigest(id).isEmpty());
    QCOMPARE(pluginSettings()->approvedPluginDigest(id), stagedDigest);
}

void QGCPluginManagerTest::_removeDiscardsStagedUpdate_test()
{
    const QString id = QStringLiteral("org.test.stagedremoved");
    const QString v1Zip = _writePackageZip(id, QStringLiteral("1.0.0"));
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());

    QGCPluginManager manager;
    QCOMPARE(manager.installPlugin(v1Zip), QString());
    QCOMPARE(manager.stagePluginUpdate(id, v2Zip), QString());
    QCOMPARE(manager.removePlugin(id), QString());
    QVERIFY(!QFileInfo::exists(PluginInstaller::pendingUpdateDir(id)));
    QVERIFY(pluginSettings()->stagedPluginDigest(id).isEmpty());

    // The staged update does not bring the plugin back
    QGCPluginManager restarted;
    restarted._loadPluginsFrom({PluginInstaller::userPluginsDir()});
    QVERIFY(!restarted._recordStore.find(id));
}

QString QGCPluginManagerTest::_writePackageAs(const QString& parentDir, const QString& dirName, const QString& id)
{
    // Written under the folder name first, then given the id, so an id such as ".." never
    // becomes part of a path
    const QString packageDir = _writePackage(parentDir, dirName, QStringLiteral("qml"));
    if (packageDir.isEmpty()) {
        return QString();
    }
    QFile manifestFile(QDir(packageDir).filePath(QStringLiteral("qgcplugin.json")));
    if (!manifestFile.open(QIODevice::ReadOnly)) {
        return QString();
    }
    QJsonObject json = QJsonDocument::fromJson(manifestFile.readAll()).object();
    manifestFile.close();
    json[QStringLiteral("id")] = id;
    if (!manifestFile.open(QIODevice::WriteOnly | QIODevice::Truncate) || manifestFile.write(QJsonDocument(json).toJson()) < 0) {
        return QString();
    }
    return packageDir;
}

void QGCPluginManagerTest::_removeDuplicateKeepsOriginal_test()
{
    // A copy of an installed package dropped beside it declares the same id. Its Remove must
    // never delete the original.
    const QString id = QStringLiteral("org.test.duplicated");
    const QString userDir = PluginInstaller::userPluginsDir();
    const QString originalDir = _writePackageAs(userDir, QStringLiteral("a-original"), id);
    const QString copyDir = _writePackageAs(userDir, QStringLiteral("b-copy"), id);
    QVERIFY(!originalDir.isEmpty() && !copyDir.isEmpty());

    QGCPluginManager manager;
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("duplicate plugin id"));
    manager._loadPluginsFrom({userDir});
    verifyExpectedLogMessage();

    // Only the record that owns the id offers Remove
    int removableRows = 0;
    for (const QVariant& item : manager.knownPlugins()) {
        const QVariantMap row = item.toMap();
        if (row[QStringLiteral("id")].toString() == id && row[QStringLiteral("removable")].toBool()) {
            ++removableRows;
        }
    }
    QCOMPARE(removableRows, 1);

    QCOMPARE(manager.removePlugin(id), QString());
    QVERIFY(!QFileInfo::exists(originalDir));
    QVERIFY(QFileInfo::exists(QDir(copyDir).filePath(QStringLiteral("qgcplugin.json"))));

    // The copy keeps its record: its files are still on disk
    QCOMPARE(manager._recordStore.records().size(), 1);
    QCOMPARE(manager._recordStore.records().first().packageDir, copyDir);
}

void QGCPluginManagerTest::_removeDotDotIdDeletesOnlyItsPackage_test()
{
    // A hand-dropped package may declare any id. Remove deletes its own folder, never the
    // folder its id would name.
    const QString userDir = PluginInstaller::userPluginsDir();
    const QString packageDir = _writePackageAs(userDir, QStringLiteral("dotdot"), QStringLiteral(".."));
    const QString otherDir = _writePackage(userDir, QStringLiteral("org.test.bystander"), QStringLiteral("qml"));
    QVERIFY(!packageDir.isEmpty() && !otherDir.isEmpty());

    const QString besidePlugins = QFileInfo(userDir).absolutePath();
    QFile sentinel(QDir(besidePlugins).filePath(QStringLiteral("dotdot-sentinel.txt")));
    QVERIFY(sentinel.open(QIODevice::WriteOnly | QIODevice::Truncate));
    sentinel.write("keep");
    sentinel.close();
    const auto removeSentinel = qScopeGuard([&sentinel] { sentinel.remove(); });

    QGCPluginManager manager;
    manager._loadPluginsFrom({userDir});
    QVERIFY(manager._recordStore.find(QStringLiteral("..")));

    QCOMPARE(manager.removePlugin(QStringLiteral("..")), QString());
    QVERIFY(!QFileInfo::exists(packageDir));
    QVERIFY(QFileInfo::exists(QDir(otherDir).filePath(QStringLiteral("qgcplugin.json"))));
    QVERIFY(QFile::exists(sentinel.fileName()));
}

void QGCPluginManagerTest::_manualInstallDiscardsStagedUpdate_test()
{
    const QString id = QStringLiteral("org.test.stagedoverridden");
    const QString v1Zip = _writePackageZip(id, QStringLiteral("1.0.0"));
    const QString v2Zip = _writePackageZip(id, QStringLiteral("2.0.0"));
    const QString v3Zip = _writePackageZip(id, QStringLiteral("3.0.0"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty() && !v3Zip.isEmpty());

    QGCPluginManager manager;
    QCOMPARE(manager.installPlugin(v1Zip), QString());
    QCOMPARE(manager.stagePluginUpdate(id, v2Zip), QString());

    // "Install plugin..." is unchanged: it replaces the package now, and the newer
    // request wins over the update staged earlier
    QCOMPARE(manager.installPlugin(v3Zip), QString());
    QCOMPARE(manager._recordStore.find(id)->manifest.version, QVersionNumber(3, 0, 0));
    QCOMPARE(manager._recordStore.find(id)->state, PluginState::Active);
    QVERIFY(!QFileInfo::exists(PluginInstaller::pendingUpdateDir(id)));
    QVERIFY(pluginSettings()->stagedPluginDigest(id).isEmpty());

    QGCPluginManager restarted;
    restarted._loadPluginsFrom({PluginInstaller::userPluginsDir()});
    QVERIFY(restarted._recordStore.find(id));
    QCOMPARE(restarted._recordStore.find(id)->manifest.version, QVersionNumber(3, 0, 0));
    QCOMPARE(restarted._recordStore.find(id)->state, PluginState::Active);
}

void QGCPluginManagerTest::_crashSentinelQuarantines_test()
{
    const QString id = QStringLiteral("org.test.crashed");

    // The previous run died inside this plugin's activation: its sentinel lingers
    QSettings settings;
    settings.setValue(QString::fromLatin1(kLoadingPluginIdKey), id);

    QGCPluginManager manager;
    expectLogMessage("PluginSystem.PluginRecordStore", QtWarningMsg, QRegularExpression("Previous run crashed while loading plugin"));
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("QGC crashed while loading this plugin last run"));
    manager._recordStore.checkCrashSentinel();
    manager._processInspected({discoveredFixture(id, QStringLiteral("Crashed Plugin"))});
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();

    // Quarantined with no activation attempt (an attempt on the bogus path would
    // have flipped the state to Failed), despite the enabled-by-default Fact
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Quarantined);
    QVERIFY(manager._recordStore.records().first().plugin == nullptr);
    QVERIFY(manager.loadedPlugins().isEmpty());

    // The lingering id was promoted to the persistent marker
    settings.sync();
    QVERIFY(settings.value(QString::fromLatin1(kLoadingPluginIdKey)).toString().isEmpty());
    QCOMPARE(settings.value(QString::fromLatin1(kCrashedPluginIdKey)).toString(), id);

    // Re-enable clears the marker and retries: activation is now attempted and
    // fails on the bogus path — proving the gate opened
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Failed to activate plugin"));
    manager.setPluginEnabled(id, true);
    verifyExpectedLogMessage();
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Failed);
    settings.sync();
    QVERIFY(settings.value(QString::fromLatin1(kCrashedPluginIdKey)).toString().isEmpty());
}

void QGCPluginManagerTest::_crashSentinelOutranksConsent_test()
{
    const QString id = QStringLiteral("org.test.crashedunapproved");
    const QString packageDir = _writePackage(PluginInstaller::userPluginsDir(), id, QStringLiteral("qml"));
    QVERIFY(!packageDir.isEmpty());

    QSettings settings;
    settings.setValue(QString::fromLatin1(kLoadingPluginIdKey), id);

    QGCPluginManager manager;
    expectLogMessage("PluginSystem.PluginRecordStore", QtWarningMsg, QRegularExpression("Previous run crashed while loading plugin"));
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("QGC crashed while loading this plugin last run"));
    manager._recordStore.checkCrashSentinel();
    manager._processInspected({QGCPluginLoader::inspectPackage(packageDir)});
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();

    // Crash quarantine outranks the consent gate: a plugin that crashed the host
    // must not be runnable by mere approval
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Quarantined);

    // Re-enable clears the crash marker but not the consent requirement
    manager.setPluginEnabled(id, true);
    QCOMPARE(manager._recordStore.records().first().state, PluginState::NeedsApproval);
    QVERIFY(manager.loadedPlugins().isEmpty());
    settings.sync();
    QVERIFY(settings.value(QString::fromLatin1(kCrashedPluginIdKey)).toString().isEmpty());
}

void QGCPluginManagerTest::_sentinelClearedAfterActivation_test()
{
    const QString id = QStringLiteral("org.test.sentinelclear");

    QGCPluginManager manager;
    expectLogMessage("PluginSystem.QGCPluginManager", QtWarningMsg, QRegularExpression("Failed to activate plugin"));
    manager._processInspected({discoveredFixture(id, QStringLiteral("Sentinel Plugin"))});
    verifyExpectedLogMessage();

    // Activation was attempted (and failed on the bogus path); a completed attempt
    // — even a failed one — must leave no lingering sentinel to blame next boot
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Failed);
    QSettings settings;
    settings.sync();
    QVERIFY(settings.value(QString::fromLatin1(kLoadingPluginIdKey)).toString().isEmpty());
    QVERIFY(settings.value(QString::fromLatin1(kCrashedPluginIdKey)).toString().isEmpty());
}

#if defined(Q_OS_MACOS)
void QGCPluginManagerTest::_quarantinedBinaryGated_test()
{
    const QString id = QStringLiteral("org.test.quarantinedbin");

    // Disabled so no code path ever tries to load the placeholder binary
    pluginSettings()->registerPlugin(id, QStringLiteral("Quarantined Binary"), false);
    pluginSettings()->pluginEnabledFact(id)->setRawValue(false);

    const QString packageDir = _writePackage(PluginInstaller::userPluginsDir(), id, QStringLiteral("sdk"));
    QVERIFY(!packageDir.isEmpty());

    QGCPluginManager manager;
    manager._processInspected({QGCPluginLoader::inspectPackage(packageDir)});
    QCOMPARE(manager._recordStore.records().first().state, PluginState::NeedsApproval);
    manager.approvePlugin(id);
    QCOMPARE(manager._recordStore.records().first().state, PluginState::Disabled);

    // The D15 partial case: manifest stays clean while a freshly-downloaded (quarantined)
    // binary is swapped in. Content is unchanged, so the consent digest still matches —
    // only the widened manifest+binary quarantine check can catch this.
    const QString binaryPath = packageDir + QStringLiteral("/bin/macos-universal/libfixture.dylib");
    const QByteArray quarantineValue = QByteArrayLiteral("0081;00000000;QGCTest;");
    QCOMPARE(setxattr(binaryPath.toUtf8().constData(), "com.apple.quarantine", quarantineValue.constData(), quarantineValue.size(), 0, 0), 0);

    QGCPluginManager restarted;
    restarted._processInspected({QGCPluginLoader::inspectPackage(packageDir)});
    QCOMPARE(restarted._recordStore.records().first().state, PluginState::NeedsApproval);
    QVERIFY2(restarted._recordStore.records().first().errorString.contains(QStringLiteral("Downloaded")), qPrintable(restarted._recordStore.records().first().errorString));
}
#endif

UT_REGISTER_TEST(QGCPluginManagerTest, TestLabel::Unit)
