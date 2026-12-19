#include "VehicleProfileSettingsUITest.h"

#include <QtCore/QLocale>
#include <QtCore/QScopeGuard>
#include <QtCore/QVariantMap>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtTest/QTest>

#include "AppSettings.h"
#include "SettingsManager.h"
#include "UnitsSettings.h"
#include "VehicleProfileEntry.h"
#include "VehicleProfileManager.h"

UT_REGISTER_TEST(VehicleProfileSettingsUITest, TestLabel::Integration)

void VehicleProfileSettingsUITest::init()
{
    UnitTest::init();

    _settings = std::make_unique<TestFixtures::SettingsFixture>();
    _settings->setFactValue(SettingsManager::instance()->unitsSettings()->weightUnits(), UnitsSettings::WeightUnitsKg);

    _vehicleDir = std::make_unique<QTemporaryDir>();
    QVERIFY(_vehicleDir->isValid());
    VehicleProfileManager::instance()->setFolder(_vehicleDir->path());
}

void VehicleProfileSettingsUITest::cleanup()
{
    QmlUITestBase::cleanup();
    VehicleProfileManager::instance()->setFolder(SettingsManager::instance()->appSettings()->vehicleSavePath());
    _vehicleDir.reset();
    _settings.reset();
}

VehicleProfileEntry* VehicleProfileSettingsUITest::_createSavedVehicle()
{
    VehicleProfileManager* const manager = VehicleProfileManager::instance();
    VehicleProfileEntry* const entry = manager->createVehicle(QStringLiteral("Survey Quad"));
    if (!entry) {
        return nullptr;
    }
    entry->setWeightKg(1.5);
    entry->setMaxFlightTimeMinutes(30);
    entry->setBatteries({QVariantMap{{QStringLiteral("cellCount"), 4}, {QStringLiteral("capacityMah"), 5000}}});
    return manager->saveVehicle(entry) ? entry : nullptr;
}

bool VehicleProfileSettingsUITest::_openEditor(const VehicleProfileEntry* entry)
{
    if (!openSettingsPage(QStringLiteral("Vehicles"))) {
        return false;
    }
    if (!clickButton(QStringLiteral("editVehicleButton_") + entry->id())) {
        return false;
    }
    return waitForDialog(QStringLiteral("Edit Vehicle"));
}

bool VehicleProfileSettingsUITest::_typeIntoField(const QString& objectName, const QString& text)
{
    QQuickItem* const field = findVisibleItem(_rootItem, objectName);
    if (!field) {
        QTest::qFail(qPrintable(QStringLiteral("Field not found: ") + objectName), __FILE__, __LINE__);
        return false;
    }
    field->forceActiveFocus();
    if (!waitForCondition([field] { return field->hasActiveFocus(); }, TestTimeout::shortMs(), objectName)) {
        QTest::qFail(qPrintable(QStringLiteral("Field never took keyboard focus: ") + objectName), __FILE__, __LINE__);
        return false;
    }
    (void) QMetaObject::invokeMethod(field, "selectAll");
    if (text.isEmpty()) {
        QTest::keyClick(_window, Qt::Key_Backspace);
    }
    for (const QChar& c : text) {
        QTest::keyClick(_window, c.toLatin1());
    }
    return true;
}

void VehicleProfileSettingsUITest::_testClearedNumberFieldsSaveZero()
{
    VehicleProfileEntry* const entry = _createSavedVehicle();
    QVERIFY(entry);

    startUI();
    if (QTest::currentTestFailed()) {
        return;
    }
    QVERIFY(_openEditor(entry));

    // A field with a validator never sends editingFinished while it is empty.
    QVERIFY(_typeIntoField(QStringLiteral("vehicleWeightField"), QString()));
    QVERIFY(_typeIntoField(QStringLiteral("vehicleMaxFlightTimeField"), QString()));
    QVERIFY(_typeIntoField(QStringLiteral("batteryCapacityField_0"), QString()));
    QVERIFY(verifyText(QStringLiteral("vehicleWeightField"), QString(), QStringLiteral("weight cleared")));

    QVERIFY(acceptDialog());
    QTRY_VERIFY_WITH_TIMEOUT(!dialogVisible(QStringLiteral("Edit Vehicle")), TestTimeout::mediumMs());

    QCOMPARE(entry->weightKg(), 0.0);
    QCOMPARE(entry->maxFlightTimeMinutes(), 0);
    const QVariantList batteries = entry->batteries();
    QCOMPARE(batteries.size(), 1);
    QCOMPARE(batteries.first().toMap().value(QStringLiteral("cellCount")).toInt(), 4);
    QCOMPARE(batteries.first().toMap().value(QStringLiteral("capacityMah")).toInt(), 0);

    stopUI();
}

void VehicleProfileSettingsUITest::_testDecimalCommaIsRefused()
{
    // A locale with a decimal comma: there a locale validator accepts "2,5", which parseFloat reads as 2.
    const QLocale previousLocale;
    QLocale::setDefault(QLocale(QLocale::German, QLocale::Germany));
    const auto localeGuard = qScopeGuard([previousLocale] { QLocale::setDefault(previousLocale); });

    VehicleProfileEntry* const entry = _createSavedVehicle();
    QVERIFY(entry);

    startUI();
    if (QTest::currentTestFailed()) {
        return;
    }
    QVERIFY(_openEditor(entry));

    QVERIFY(_typeIntoField(QStringLiteral("vehicleWeightField"), QStringLiteral("2,5")));
    QVERIFY(verifyText(QStringLiteral("vehicleWeightField"), QStringLiteral("25"), QStringLiteral("comma refused")));
    QVERIFY(_typeIntoField(QStringLiteral("vehicleMaxPayloadField"), QStringLiteral("0.75")));
    QVERIFY(_typeIntoField(QStringLiteral("vehicleMaxFlightTimeField"), QStringLiteral("1,200")));
    QVERIFY(verifyText(QStringLiteral("vehicleMaxFlightTimeField"), QStringLiteral("1200"), QStringLiteral("separator refused")));

    QVERIFY(acceptDialog());
    QTRY_VERIFY_WITH_TIMEOUT(!dialogVisible(QStringLiteral("Edit Vehicle")), TestTimeout::mediumMs());

    QCOMPARE(entry->weightKg(), 25.0);
    QCOMPARE(entry->maxPayloadKg(), 0.75);
    QCOMPARE(entry->maxFlightTimeMinutes(), 1200);

    stopUI();
}
