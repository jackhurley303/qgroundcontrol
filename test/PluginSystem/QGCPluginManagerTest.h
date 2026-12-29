#pragma once

#include <QtCore/QJsonObject>

#include "BaseClasses/TempDirectoryTest.h"

/// TempDirectoryTest: the consent-model tests (D10/D15) build real package
/// directories on disk — under a test-scoped user plugins dir for the untrusted
/// class, under a plain temp dir for the trusted (bundle-dir) class.
class QGCPluginManagerTest : public TempDirectoryTest
{
    Q_OBJECT

private slots:
    void init() override;

    void _disabledNeverActivated_test();
    void _incompatibleRecorded_test();
    void _settingsKeyedById_test();
    void _failedWithoutIdNotRegistered_test();
    void _duplicateIdFails_test();
    void _setPluginEnabledPersistsAndReconciles_test();
    void _reloadUnknownId_test();
    void _reloadKeepsIdentityOnFailedInspect_test();
    void _knownPluginsReflectsRecords_test();
    void _sourceTextNamesWhoManagesThePlugin_test();
    void _buildTextOnlyWhereABuildCanBeNamed_test();
    void _contributionsAddedAndRemoved_test();
    void _flyViewMapItems_test();
    void _loggingControllerFromManifest_test();
    void _notifyEpilogueEmitsOnce_test();
    void _notifyEpilogueOwnsReplayExtension_test();
    void _replayVideoAllowsFullScreen_test();
    void _lateActivationResolvesPluginQml_test();

    void _teardownInvertsActivation_test();
    void _shutdownMatchesDisableEndState_test();
    void _teardownDropsDerivedPointers_test();
    void _activeReloadEmitsEpilogueOnce_test();
    void _inPlaceUpgradeMarksStaleImage_test();

    void _userDirPluginNeedsApprovalFirstSight_test();
    void _approvalActivatesAndPersists_test();
    void _changedContentReprompts_test();
    void _bundleDirPluginTrusted_test();

    void _stagedUpdateActivatesWithoutPrompt_test();
    void _installReplacesRenamedFolder_test();
    void _installListsOldCopyItCannotDelete_test();
    void _installThatCannotLoadKeepsRenamedFolder_test();
    void _installThatCannotLoadKeepsBundledPlugin_test();
    void _stageForOtherIdRefused_test();
    void _editedStagedUpdatePrompts_test();
    void _failedUpdateKeepsOldActive_test();
    void _delayedUpdateActivatesWithoutPrompt_test();
    void _removeDiscardsStagedUpdate_test();
    void _removeDuplicateKeepsOriginal_test();
    void _removeDotDotIdDeletesOnlyItsPackage_test();
    void _manualInstallDiscardsStagedUpdate_test();

    void _crashSentinelQuarantines_test();
    void _crashSentinelOutranksConsent_test();
    void _sentinelClearedAfterActivation_test();
#if defined(Q_OS_MACOS)
    void _quarantinedBinaryGated_test();
#endif

private:
    // Writes a package directory <parentDir>/<id>/ with a valid manifest (tier "qml",
    // or "sdk" with a placeholder bin/ binary); returns the package dir path.
    QString _writePackage(const QString& parentDir, const QString& id, const QString& tier, const QString& description = QStringLiteral("Manager fixture"));
    // Writes a tier-qml .qgcplugin zip for id at version; returns the absolute zip path.
    // The manifest declares qmlApiVersion unless it is 0.
    QString _writePackageZip(const QString& id, const QString& version, int qmlApiVersion = 0);
    // Writes a tier-qml package into the folder <parentDir>/<dirName>/ whose manifest
    // declares id, as a hand-dropped package can; returns the package dir path.
    QString _writePackageAs(const QString& parentDir, const QString& dirName, const QString& id);
};
