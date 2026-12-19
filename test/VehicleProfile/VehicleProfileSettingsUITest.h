#pragma once

#include <memory>

#include <QtCore/QString>
#include <QtCore/QTemporaryDir>

#include "Fixtures/RAIIFixtures.h"
#include "QmlUITestBase.h"

class QQuickItem;
class VehicleProfileEntry;

/// UI tests for the number fields of the Settings > Vehicles edit dialog: what a field shows is
/// what Save writes, a cleared field saves zero, and a decimal comma cannot reach the value.
/// The vehicle list is a temporary folder, so the tests never touch the user's vehicles.
class VehicleProfileSettingsUITest : public QmlUITestBase
{
    Q_OBJECT

private slots:
    void init() override;
    void cleanup() override;
    void _testClearedNumberFieldsSaveZero();
    void _testDecimalCommaIsRefused();

private:
    /// Creates and saves a vehicle with a weight, a flight time and one battery.
    VehicleProfileEntry* _createSavedVehicle();
    /// Opens Settings > Vehicles and the edit dialog of `entry`.
    bool _openEditor(const VehicleProfileEntry* entry);
    /// Gives the field keyboard focus, selects its text and types `text` over it with key events.
    bool _typeIntoField(const QString& objectName, const QString& text);

    std::unique_ptr<TestFixtures::SettingsFixture> _settings;
    std::unique_ptr<QTemporaryDir> _vehicleDir;
};
