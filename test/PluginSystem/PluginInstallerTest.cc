#include "PluginInstallerTest.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopeGuard>
#include <QtCore/QStandardPaths>

#include "PluginInstaller.h"
#include "PluginManifest.h"
#include "QGCPluginLoader.h"

#if defined(Q_OS_WIN)
#include <qt_windows.h>
#else
#include <unistd.h>
#endif

namespace {

// CRC-32 (IEEE 802.3, reflected) over an entry's bytes — the zip reader rejects an
// entry whose stored checksum doesn't match, so this has to be the real thing.
quint32 crc32Of(const QByteArray& data)
{
    quint32 crc = 0xFFFFFFFFu;
    for (const char byte : data) {
        crc ^= static_cast<quint8>(byte);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
        }
    }
    return ~crc;
}

void appendU16(QByteArray& out, quint16 value)
{
    out.append(static_cast<char>(value & 0xFF));
    out.append(static_cast<char>((value >> 8) & 0xFF));
}

void appendU32(QByteArray& out, quint32 value)
{
    appendU16(out, static_cast<quint16>(value & 0xFFFF));
    appendU16(out, static_cast<quint16>((value >> 16) & 0xFFFF));
}

}  // namespace

void PluginInstallerTest::init()
{
    TempDirectoryTest::init();

    // Redirects QStandardPaths::AppDataLocation (and therefore
    // PluginInstaller::userPluginsDir()) to a Qt-managed, test-scoped location instead
    // of the developer's real application-support directory.
    QStandardPaths::setTestModeEnabled(true);
    QDir(PluginInstaller::userPluginsDir()).removeRecursively();
}

QJsonObject PluginInstallerTest::_validManifestJson(const QString& id, const QString& version)
{
    QJsonObject json;
    json[QStringLiteral("id")] = id;
    json[QStringLiteral("name")] = QStringLiteral("Test Package");
    json[QStringLiteral("version")] = version;
    json[QStringLiteral("vendor")] = QStringLiteral("Test Org");
    json[QStringLiteral("description")] = QStringLiteral("Installer fixture");
    json[QStringLiteral("tier")] = QStringLiteral("qml");
    QJsonObject hostVersion;
    hostVersion[QStringLiteral("min")] = QStringLiteral("5.0");
    hostVersion[QStringLiteral("max")] = QString();
    json[QStringLiteral("hostVersion")] = hostVersion;
    json[QStringLiteral("contributes")] = QJsonObject();
    return json;
}

QJsonObject PluginInstallerTest::_internalTierManifestJson(const QString& id)
{
    QJsonObject json = _validManifestJson(id);
    json[QStringLiteral("tier")] = QStringLiteral("internal");
    json[QStringLiteral("apiVersion")] = 1;
    json[QStringLiteral("hostBuildId")] = QStringLiteral("some-other-build");
    return json;
}

QString PluginInstallerTest::_writeZip(const QString& zipRelPath, const QMap<QString, QByteArray>& entries)
{
    QList<QPair<QString, QByteArray>> ordered;
    ordered.reserve(entries.size());
    for (auto it = entries.constBegin(); it != entries.constEnd(); ++it) {
        ordered.append({it.key(), it.value()});
    }
    return _writeZipOrdered(zipRelPath, ordered);
}

QByteArray storedZipArchive(const QList<QPair<QString, QByteArray>>& entries)
{
    // Minimal zip writer: STORED (uncompressed) entries, one local file header each,
    // then the central directory and the end-of-central-directory record. QGC only ever
    // reads archives, so nothing in production can write one — and a few headers here
    // are cheaper than carrying a compression library for the test's sake alone.
    constexpr quint16 kVersion = 20;  // 2.0, host 0 (MS-DOS): external attrs are DOS attrs
    constexpr quint16 kMethodStored = 0;
    constexpr quint16 kDosTime = 0;
    constexpr quint16 kDosDate = 0x0021;  // 1980-01-01, the earliest representable DOS date
    constexpr quint32 kDosDirectoryAttr = 0x10;

    QByteArray localHeaders;
    QByteArray centralDirectory;
    quint16 entryCount = 0;

    for (const auto& [entryName, content] : entries) {
        const QByteArray name = entryName.toUtf8();
        const quint32 crc = crc32Of(content);
        const quint32 size = static_cast<quint32>(content.size());
        const quint32 localOffset = static_cast<quint32>(localHeaders.size());
        // A trailing '/' is what marks a directory entry; the DOS attribute bit says so
        // a second time, for readers that trust attributes over the name.
        const quint32 externalAttrs = entryName.endsWith(QLatin1Char('/')) ? kDosDirectoryAttr : 0;

        appendU32(localHeaders, 0x04034b50);
        appendU16(localHeaders, kVersion);
        appendU16(localHeaders, 0);  // general purpose bit flags
        appendU16(localHeaders, kMethodStored);
        appendU16(localHeaders, kDosTime);
        appendU16(localHeaders, kDosDate);
        appendU32(localHeaders, crc);
        appendU32(localHeaders, size);  // compressed size == uncompressed size when stored
        appendU32(localHeaders, size);
        appendU16(localHeaders, static_cast<quint16>(name.size()));
        appendU16(localHeaders, 0);  // extra field length
        localHeaders.append(name);
        localHeaders.append(content);

        appendU32(centralDirectory, 0x02014b50);
        appendU16(centralDirectory, kVersion);  // version made by
        appendU16(centralDirectory, kVersion);  // version needed to extract
        appendU16(centralDirectory, 0);
        appendU16(centralDirectory, kMethodStored);
        appendU16(centralDirectory, kDosTime);
        appendU16(centralDirectory, kDosDate);
        appendU32(centralDirectory, crc);
        appendU32(centralDirectory, size);
        appendU32(centralDirectory, size);
        appendU16(centralDirectory, static_cast<quint16>(name.size()));
        appendU16(centralDirectory, 0);  // extra field length
        appendU16(centralDirectory, 0);  // file comment length
        appendU16(centralDirectory, 0);  // disk number where the file starts
        appendU16(centralDirectory, 0);  // internal file attributes
        appendU32(centralDirectory, externalAttrs);
        appendU32(centralDirectory, localOffset);
        centralDirectory.append(name);

        ++entryCount;
    }

    QByteArray archive = localHeaders;
    const quint32 centralDirectoryOffset = static_cast<quint32>(archive.size());
    archive.append(centralDirectory);

    appendU32(archive, 0x06054b50);
    appendU16(archive, 0);           // number of this disk
    appendU16(archive, 0);           // disk where the central directory starts
    appendU16(archive, entryCount);  // central directory entries on this disk
    appendU16(archive, entryCount);  // central directory entries in total
    appendU32(archive, static_cast<quint32>(centralDirectory.size()));
    appendU32(archive, centralDirectoryOffset);
    appendU16(archive, 0);  // archive comment length

    return archive;
}

PackageMoveBlocker::PackageMoveBlocker(const QString& packageDir)
{
#if defined(Q_OS_WIN)
    // Without FILE_SHARE_DELETE, no directory above the open file can be renamed.
    const QString manifestPath = QDir::toNativeSeparators(QDir(packageDir).filePath(QStringLiteral("qgcplugin.json")));
    const HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(manifestPath.utf16()), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        _handle = handle;
        _blocking = true;
    }
#else
    _parentDir = QFileInfo(packageDir).absolutePath();
    _originalPermissions = QFile::permissions(_parentDir);
    _blocking = unsupportedReason().isEmpty() && QFile::setPermissions(_parentDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
#endif
}

PackageMoveBlocker::~PackageMoveBlocker()
{
    release();
}

QString PackageMoveBlocker::unsupportedReason()
{
#if !defined(Q_OS_WIN)
    if (geteuid() == 0) {
        return QStringLiteral("root ignores directory write permission, so a move cannot be made to fail");
    }
#endif
    return QString();
}

void PackageMoveBlocker::release()
{
    if (!_blocking) {
        return;
    }
    _blocking = false;
#if defined(Q_OS_WIN)
    CloseHandle(_handle);
    _handle = nullptr;
#else
    QFile::setPermissions(_parentDir, _originalPermissions);
#endif
}

QString PluginInstallerTest::_writeZipOrdered(const QString& zipRelPath, const QList<QPair<QString, QByteArray>>& entries)
{
    const QByteArray archive = storedZipArchive(entries);

    const QString zipPath = tempPath(zipRelPath);
    QFile file(zipPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return QString();
    }
    if (file.write(archive) != archive.size()) {
        return QString();
    }
    file.close();

    return zipPath;
}

QString PluginInstallerTest::_writeUstarTar(const QString& tarRelPath, const QString& entryName, const QByteArray& content)
{
    // Minimal single-entry POSIX ustar archive: one 512-byte header, the content padded to
    // a 512-byte boundary, then two zero blocks to mark the end.
    constexpr int kBlockSize = 512;
    QByteArray header(kBlockSize, '\0');

    const QByteArray name = entryName.toUtf8();
    header.replace(0, name.size(), name);                      // name
    header.replace(100, 8, QByteArray("0000644\0", 8));        // mode
    header.replace(108, 8, QByteArray("0000000\0", 8));        // uid
    header.replace(116, 8, QByteArray("0000000\0", 8));        // gid
    const QByteArray sizeField = QByteArray::number(content.size(), 8).rightJustified(11, '0');
    header.replace(124, 11, sizeField);                        // size (octal)
    header.replace(136, 12, QByteArray("00000000000\0", 12));  // mtime
    header[156] = '0';                                         // typeflag: regular
    header.replace(257, 6, QByteArray("ustar\0", 6));          // magic
    header.replace(263, 2, QByteArray("00", 2));               // version

    // Checksum is computed with the checksum field itself read as spaces.
    header.replace(148, 8, QByteArray(8, ' '));
    quint32 checksum = 0;
    for (const char byte : header) {
        checksum += static_cast<quint8>(byte);
    }
    header.replace(148, 7, QByteArray::number(checksum, 8).rightJustified(6, '0') + QByteArray("\0", 1));
    header[155] = ' ';

    QByteArray archive = header;
    archive.append(content);
    if (const int remainder = archive.size() % kBlockSize; remainder != 0) {
        archive.append(QByteArray(kBlockSize - remainder, '\0'));
    }
    archive.append(QByteArray(2 * kBlockSize, '\0'));

    const QString tarPath = tempPath(tarRelPath);
    QFile file(tarPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return QString();
    }
    if (file.write(archive) != archive.size()) {
        return QString();
    }
    file.close();

    return tarPath;
}

void PluginInstallerTest::_installGoodZipSucceeds_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.goodpkg"))).toJson();
    entries[QStringLiteral("qml/View.qml")] = QByteArrayLiteral("import QtQuick\nItem {}\n");

    const QString zipPath = _writeZip(QStringLiteral("good.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    QVERIFY2(result.success, qPrintable(result.errorString));
    QCOMPARE(result.pluginId, QStringLiteral("org.test.goodpkg"));

    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath("org.test.goodpkg");
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/qgcplugin.json")));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/qml/View.qml")));
}

void PluginInstallerTest::_installUnderNonEnglishPathSucceeds_test()
{
    // The application name is a folder in the plugins path, as a Windows user name is
    const QString folderName = QStringLiteral("José_日本");
    const QString originalName = QCoreApplication::applicationName();
    const auto restoreName = qScopeGuard([&]() {
        // The plugins folder's parent is this test's own app-data folder
        QDir(QFileInfo(PluginInstaller::userPluginsDir()).absolutePath()).removeRecursively();
        QCoreApplication::setApplicationName(originalName);
    });
    QCoreApplication::setApplicationName(folderName);
    QVERIFY2(PluginInstaller::userPluginsDir().contains(folderName), qPrintable(PluginInstaller::userPluginsDir()));

    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.unicodepkg"))).toJson();
    entries[QStringLiteral("qml/View.qml")] = QByteArrayLiteral("import QtQuick\nItem {}\n");
    const QString zipPath = _writeZip(folderName + QStringLiteral(".qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    QVERIFY2(result.success, qPrintable(result.errorString));

    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath("org.test.unicodepkg");
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/qgcplugin.json")));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/qml/View.qml")));
}

void PluginInstallerTest::_installManifestlessZipRejected_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qml/View.qml")] = QByteArrayLiteral("import QtQuick\nItem {}\n");

    const QString zipPath = _writeZip(QStringLiteral("nomanifest.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("archive does not contain qgcplugin.json at its root"));
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("qgcplugin.json")), qPrintable(result.errorString));

    QVERIFY(!QDir(QDir(PluginInstaller::userPluginsDir()).filePath("org.test.goodpkg")).exists());
}

void PluginInstallerTest::_installMalformedManifestRejected_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QByteArrayLiteral("{ this is not valid json");

    const QString zipPath = _writeZip(QStringLiteral("malformed.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("malformed qgcplugin.json"));
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("malformed")), qPrintable(result.errorString));
}

void PluginInstallerTest::_installMissingFileRejected_test()
{
    expectLogMessage("Utilities.QGCCompression", QtWarningMsg, QRegularExpression("File does not exist"));
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("as a zip archive"));
    const PluginInstallResult result = PluginInstaller::installFromFile(tempPath(QStringLiteral("nonexistent.qgcplugin")));
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY(!result.errorString.isEmpty());
}

void PluginInstallerTest::_installCorruptZipRejected_test()
{
    // Exists, but is not an archive: the failure has to come from the reader, not from
    // a missing-file check, and it must not leave a half-built package behind.
    const QString zipPath = tempPath(QStringLiteral("corrupt.qgcplugin"));
    QFile corrupt(zipPath);
    QVERIFY(corrupt.open(QIODevice::WriteOnly | QIODevice::Truncate));
    corrupt.write("not an archive at all");
    corrupt.close();

    expectLogMessage("Utilities.QGClibarchive", QtWarningMsg, QRegularExpression("Unrecognized archive format"));
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("as a zip archive"));
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("zip archive")), qPrintable(result.errorString));
}

void PluginInstallerTest::_installDuplicateManifestRejected_test()
{
    // Zip allows a name to repeat. A by-name lookup answers with the first match while
    // extraction writes every entry in order, so accepting this would mean validating one
    // manifest and installing another.
    QList<QPair<QString, QByteArray>> entries;
    entries.append({QStringLiteral("qgcplugin.json"), QJsonDocument(_validManifestJson(QStringLiteral("org.test.benign"))).toJson()});
    entries.append({QStringLiteral("qgcplugin.json"), QJsonDocument(_validManifestJson(QStringLiteral("org.test.smuggled"))).toJson()});

    const QString zipPath = _writeZipOrdered(QStringLiteral("dupmanifest.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("copies of qgcplugin.json"));
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);

    QVERIFY(!QDir(QDir(PluginInstaller::userPluginsDir()).filePath("org.test.benign")).exists());
    QVERIFY(!QDir(QDir(PluginInstaller::userPluginsDir()).filePath("org.test.smuggled")).exists());
}

void PluginInstallerTest::_installNonZipContainerRejected_test()
{
    // A .qgcplugin that is really a tar. libarchive reads every format it was built with,
    // so without an explicit format check this would extract — and tar carries entry types
    // (hardlinks, device nodes) that the entry-name checks cannot see.
    const QString tarPath =
        _writeUstarTar(QStringLiteral("actually.qgcplugin"), QStringLiteral("qgcplugin.json"), QJsonDocument(_validManifestJson(QStringLiteral("org.test.tarpkg"))).toJson());
    QVERIFY(!tarPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("is not a zip archive"));
    const PluginInstallResult result = PluginInstaller::installFromFile(tarPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("not a zip")), qPrintable(result.errorString));

    QVERIFY(!QDir(QDir(PluginInstaller::userPluginsDir()).filePath("org.test.tarpkg")).exists());
}

void PluginInstallerTest::_installNestedEntriesExtracted_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.nested"))).toJson();
    entries[QStringLiteral("resources/")] = QByteArray();
    entries[QStringLiteral("resources/icons/plugin.svg")] = QByteArrayLiteral("<svg/>");
    entries[QStringLiteral("qml/pages/Deeply/Nested/View.qml")] = QByteArrayLiteral("import QtQuick\nItem {}\n");

    const QString zipPath = _writeZip(QStringLiteral("nested.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    QVERIFY2(result.success, qPrintable(result.errorString));

    // Parent directories are created for entries that have no directory entry of their
    // own, and content survives the round trip intact.
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath("org.test.nested");
    QVERIFY(QDir(installedDir + QStringLiteral("/resources/icons")).exists());
    QVERIFY(QDir(installedDir + QStringLiteral("/qml/pages/Deeply/Nested")).exists());

    QFile nested(installedDir + QStringLiteral("/qml/pages/Deeply/Nested/View.qml"));
    QVERIFY(nested.open(QIODevice::ReadOnly));
    QCOMPARE(nested.readAll(), QByteArrayLiteral("import QtQuick\nItem {}\n"));
}

void PluginInstallerTest::_installAbsolutePathEntryRejected_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.abspkg"))).toJson();
    entries[QStringLiteral("/tmp/qgc_abs_escape.txt")] = QByteArrayLiteral("payload");

    const QString zipPath = _writeZip(QStringLiteral("abs.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("has an unsafe path"));
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("unsafe")), qPrintable(result.errorString));

    QVERIFY(!QFile::exists(QStringLiteral("/tmp/qgc_abs_escape.txt")));
    QVERIFY(!QDir(QDir(PluginInstaller::userPluginsDir()).filePath("org.test.abspkg")).exists());
}

void PluginInstallerTest::_installZipSlipEntryRejected_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.slippkg"))).toJson();
    entries[QStringLiteral("../../escaped.txt")] = QByteArrayLiteral("payload");

    const QString zipPath = _writeZip(QStringLiteral("slip.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("has an unsafe path"));
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("unsafe")), qPrintable(result.errorString));

    // The escape attempt must not have landed anywhere outside the plugins dir either.
    QVERIFY(!QFile::exists(tempPath(QStringLiteral("../escaped.txt"))));
}

void PluginInstallerTest::_idCollisionReplaces_test()
{
    QMap<QString, QByteArray> v1Entries;
    v1Entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.collide"), QStringLiteral("1.0.0"))).toJson();
    v1Entries[QStringLiteral("old-only.txt")] = QByteArrayLiteral("v1");
    const QString v1Zip = _writeZip(QStringLiteral("v1.qgcplugin"), v1Entries);
    QVERIFY(!v1Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);

    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath("org.test.collide");
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/old-only.txt")));

    QMap<QString, QByteArray> v2Entries;
    v2Entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.collide"), QStringLiteral("2.0.0"))).toJson();
    const QString v2Zip = _writeZip(QStringLiteral("v2.qgcplugin"), v2Entries);
    QVERIFY(!v2Zip.isEmpty());

    const PluginInstallResult result = PluginInstaller::installFromFile(v2Zip);
    QVERIFY2(result.success, qPrintable(result.errorString));

    // v1's file is gone (full replace, not a merge) and the manifest is v2's.
    QVERIFY(!QFile::exists(installedDir + QStringLiteral("/old-only.txt")));
    QFile manifestFile(installedDir + QStringLiteral("/qgcplugin.json"));
    QVERIFY(manifestFile.open(QIODevice::ReadOnly));
    const QJsonObject onDisk = QJsonDocument::fromJson(manifestFile.readAll()).object();
    QCOMPARE(onDisk[QStringLiteral("version")].toString(), QStringLiteral("2.0.0"));
}

void PluginInstallerTest::_installThatCannotLoadKeepsOldPackage_test()
{
    const QString id = QStringLiteral("org.test.installincompatible");
    const QString v1Zip = _writePackageZip(QStringLiteral("install-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    QJsonObject future = _validManifestJson(id, QStringLiteral("2.0.0"));
    future[QStringLiteral("qmlApiVersion")] = QGCPluginQmlApiLevel + 1;
    const QString v2Zip = _writePackageZip(QStringLiteral("install-v2.qgcplugin"), future, QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    const QDir pluginsDir(PluginInstaller::userPluginsDir());

    // Installed in a folder not named after its id, which only the caller knows
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("the new package cannot load"));
    QVERIFY(!PluginInstaller::installFromFile(v2Zip, {id}).success);
    verifyExpectedLogMessage();
    QVERIFY(!QFileInfo::exists(pluginsDir.filePath(id)));

    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("the new package cannot load"));
    QVERIFY(!PluginInstaller::installFromFile(v2Zip).success);
    verifyExpectedLogMessage();
    QCOMPARE(_manifestVersionAt(pluginsDir.filePath(id)), QStringLiteral("1.0.0"));
    QVERIFY(QFileInfo::exists(pluginsDir.filePath(id + QStringLiteral("/v1-only.txt"))));
}

void PluginInstallerTest::_installKeepsOtherPluginInFolder_test()
{
    const QString id = QStringLiteral("org.test.takenfolder");
    const QString otherId = QStringLiteral("org.test.occupant");
    const QDir pluginsDir(PluginInstaller::userPluginsDir());
    const QString otherZip = _writePackageZip(QStringLiteral("occupant.qgcplugin"), _validManifestJson(otherId), QStringLiteral("occupant.txt"));
    const QString zip = _writePackageZip(QStringLiteral("taken.qgcplugin"), _validManifestJson(id), QStringLiteral("taken.txt"));
    QVERIFY(!otherZip.isEmpty() && !zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(otherZip).success);
    QVERIFY(QDir().rename(pluginsDir.filePath(otherId), pluginsDir.filePath(id)));

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("holds another plugin"));
    QVERIFY(!PluginInstaller::installFromFile(zip).success);
    verifyExpectedLogMessage();
    QVERIFY(QFileInfo::exists(pluginsDir.filePath(id + QStringLiteral("/occupant.txt"))));
}

void PluginInstallerTest::_removeCleansDirectory_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.removeme"))).toJson();
    const QString zipPath = _writeZip(QStringLiteral("removeme.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(zipPath).success);

    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath("org.test.removeme");
    QVERIFY(QDir(installedDir).exists());

    const PluginInstallResult result = PluginInstaller::removePackage(installedDir);
    QVERIFY2(result.success, qPrintable(result.errorString));
    QVERIFY(!QDir(installedDir).exists());
}

void PluginInstallerTest::_removeUnknownIdFails_test()
{
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("no installed package at"));
    const PluginInstallResult result = PluginInstaller::removePackage(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral("org.test.neverinstalled")));
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY(!result.errorString.isEmpty());
}

void PluginInstallerTest::_removeRefusesPathOutsidePackages_test()
{
    const QString pluginsDir = PluginInstaller::userPluginsDir();
    QVERIFY(QDir().mkpath(QDir(pluginsDir).filePath(QStringLiteral(".pending/org.test.staged"))));

    // A file beside the plugins directory, which a path ending in ".." would reach
    const QString besidePlugins = QFileInfo(pluginsDir).absolutePath();
    QFile sentinel(QDir(besidePlugins).filePath(QStringLiteral("remove-sentinel.txt")));
    QVERIFY(sentinel.open(QIODevice::WriteOnly | QIODevice::Truncate));
    sentinel.write("keep");
    sentinel.close();
    const auto removeSentinel = qScopeGuard([&sentinel] { sentinel.remove(); });

    const QStringList refused = {
        QDir(pluginsDir).filePath(QStringLiteral("..")),
        pluginsDir,
        QDir(pluginsDir).filePath(QStringLiteral(".pending")),
        QDir(pluginsDir).filePath(QStringLiteral(".pending/org.test.staged")),
        QString(),
    };
    for (const QString& path : refused) {
        expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("is not a package in the user plugins directory"));
        const PluginInstallResult result = PluginInstaller::removePackage(path);
        verifyExpectedLogMessage();
        QVERIFY2(!result.success, qPrintable(path));
    }

    QVERIFY(QFile::exists(sentinel.fileName()));
    QVERIFY(QDir(QDir(pluginsDir).filePath(QStringLiteral(".pending/org.test.staged"))).exists());
}

void PluginInstallerTest::_reinstallFailedExtractKeepsOldPackage_test()
{
    const QString id = QStringLiteral("org.test.badreinstall");
    const QString v1Zip = _writePackageZip(QStringLiteral("bad-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    QVERIFY(!v1Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);

    // v2 passes every check made before extraction, because the manifest entry is intact.
    // One byte of a stored payload is changed, so its checksum no longer matches and the
    // extraction fails.
    const QByteArray payload = QByteArrayLiteral("payload that fails its checksum");
    QByteArray archive = storedZipArchive({
        {QStringLiteral("qgcplugin.json"), QJsonDocument(_validManifestJson(id, QStringLiteral("2.0.0"))).toJson()},
        {QStringLiteral("v2-only.txt"), payload},
    });
    const qsizetype payloadAt = archive.indexOf(payload);
    QVERIFY(payloadAt >= 0);
    archive[payloadAt] = 'X';
    const QString v2Zip = tempPath(QStringLiteral("bad-v2.qgcplugin"));
    QFile v2File(v2Zip);
    QVERIFY(v2File.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(v2File.write(archive), archive.size());
    v2File.close();

    expectLogMessage("Utilities.QGClibarchive", QtWarningMsg, QRegularExpression("ZIP bad CRC"));
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("Extraction of.*failed"));
    const PluginInstallResult result = PluginInstaller::installFromFile(v2Zip);
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("could not extract")), qPrintable(result.errorString));

    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("1.0.0"));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/v1-only.txt")));
    QVERIFY(!QFile::exists(installedDir + QStringLiteral("/v2-only.txt")));
}

void PluginInstallerTest::_reinstallBlockedMoveKeepsOldPackage_test()
{
    if (const QString reason = PackageMoveBlocker::unsupportedReason(); !reason.isEmpty()) {
        QSKIP(qPrintable(reason));
    }

    const QString id = QStringLiteral("org.test.lockedreinstall");
    const QString v1Zip = _writePackageZip(QStringLiteral("lockedre-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("lockedre-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);

    // The install before this one left the staging parents in place, so v2 still extracts.
    // Only the move of the installed package fails, as a loaded DLL can make it fail on Windows.
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    QVERIFY(QDir().mkpath(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".previous"))));
    PackageMoveBlocker blocker(installedDir);
    QVERIFY(blocker.isBlocking());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("Install of.*failed.*could not move the installed package aside"));
    const PluginInstallResult result = PluginInstaller::installFromFile(v2Zip);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    blocker.release();

    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("1.0.0"));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/v1-only.txt")));
    QVERIFY(!QFile::exists(installedDir + QStringLiteral("/v2-only.txt")));
    QVERIFY(!QFileInfo::exists(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".incoming/") + id)));

    // With the block gone, the same package installs
    const PluginInstallResult retried = PluginInstaller::installFromFile(v2Zip);
    QVERIFY2(retried.success, qPrintable(retried.errorString));
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("2.0.0"));
    QVERIFY(!QFile::exists(installedDir + QStringLiteral("/v1-only.txt")));
}

void PluginInstallerTest::_removeDeletesReplacedCopy_test()
{
    const QString id = QStringLiteral("org.test.removereplaced");
    const QString zipPath = _writePackageZip(QStringLiteral("removereplaced.qgcplugin"), _validManifestJson(id), QStringLiteral("keep.txt"));
    QVERIFY(!zipPath.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(zipPath).success);

    // An update which could not delete the version it replaced, for example a loaded DLL on Windows
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    const QString previousDir = QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".previous/") + id);
    QVERIFY(QDir().mkpath(QFileInfo(previousDir).absolutePath()));
    QVERIFY(QDir().rename(installedDir, previousDir));
    QVERIFY(PluginInstaller::installFromFile(zipPath).success);
    QVERIFY(QFileInfo::exists(previousDir));

    const PluginInstallResult result = PluginInstaller::removePackage(installedDir);
    QVERIFY2(result.success, qPrintable(result.errorString));
    QVERIFY(!QFileInfo::exists(previousDir));

    // The next start must not bring the removed plugin back
    QVERIFY(PluginInstaller::applyPendingUpdates().isEmpty());
    QVERIFY(!QFileInfo::exists(installedDir));
}

void PluginInstallerTest::_removeBlockedMoveKeepsPackage_test()
{
    if (const QString reason = PackageMoveBlocker::unsupportedReason(); !reason.isEmpty()) {
        QSKIP(qPrintable(reason));
    }

    const QString id = QStringLiteral("org.test.lockedremove");
    const QString zipPath = _writePackageZip(QStringLiteral("lockedremove.qgcplugin"), _validManifestJson(id), QStringLiteral("keep.txt"));
    QVERIFY(!zipPath.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(zipPath).success);

    // A loaded DLL can make the move fail on Windows. The package must then stay whole.
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    QVERIFY(QDir().mkpath(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".removing"))));
    PackageMoveBlocker blocker(installedDir);
    QVERIFY(blocker.isBlocking());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("could not remove"));
    const PluginInstallResult result = PluginInstaller::removePackage(installedDir);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    blocker.release();

    QVERIFY(QFile::exists(installedDir + QStringLiteral("/qgcplugin.json")));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/keep.txt")));

    const PluginInstallResult retry = PluginInstaller::removePackage(installedDir);
    QVERIFY2(retry.success, qPrintable(retry.errorString));
    QVERIFY(!QFileInfo::exists(installedDir));
    QVERIFY(!QFileInfo::exists(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".removing/") + id)));
}

void PluginInstallerTest::_removeLinkedPackageKeepsTarget_test()
{
#if defined(Q_OS_WIN)
    QSKIP("QFile::link() makes a .lnk shortcut on Windows, not a directory link");
#else
    const QString targetDir = createSubDir(QStringLiteral("linked-source"));
    QVERIFY(!targetDir.isEmpty());
    QVERIFY(createFile(QStringLiteral("linked-source/source.txt"), QByteArrayLiteral("keep")));

    const QString pluginsDir = PluginInstaller::userPluginsDir();
    QVERIFY(QDir().mkpath(pluginsDir));
    const QString linkPath = QDir(pluginsDir).filePath(QStringLiteral("org.test.linked"));
    createSymlinkOrSkip(targetDir, linkPath);

    const PluginInstallResult result = PluginInstaller::removePackage(linkPath);
    QVERIFY2(result.success, qPrintable(result.errorString));
    QVERIFY(!QFileInfo(linkPath).isSymLink());
    QVERIFY(QFile::exists(tempPath(QStringLiteral("linked-source/source.txt"))));
#endif
}

void PluginInstallerTest::_reinstallOverLinkKeepsTarget_test()
{
#if defined(Q_OS_WIN)
    QSKIP("QFile::link() makes a .lnk shortcut on Windows, not a directory link");
#else
    const QString id = QStringLiteral("org.test.linkreinstall");
    const QString targetDir = createSubDir(QStringLiteral("linkreinstall-source"));
    QVERIFY(!targetDir.isEmpty());
    QVERIFY(createFile(QStringLiteral("linkreinstall-source/source.txt"), QByteArrayLiteral("keep")));

    const QString pluginsDir = PluginInstaller::userPluginsDir();
    QVERIFY(QDir().mkpath(pluginsDir));
    const QString installedDir = QDir(pluginsDir).filePath(id);
    createSymlinkOrSkip(targetDir, installedDir);

    const QString zipPath = _writePackageZip(QStringLiteral("linkreinstall.qgcplugin"), _validManifestJson(id), QStringLiteral("installed.txt"));
    QVERIFY(!zipPath.isEmpty());
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    QVERIFY2(result.success, qPrintable(result.errorString));

    QVERIFY(!QFileInfo(installedDir).isSymLink());
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/installed.txt")));
    QVERIFY(QFile::exists(tempPath(QStringLiteral("linkreinstall-source/source.txt"))));
#endif
}

void PluginInstallerTest::_applySweepsLeftoverStaging_test()
{
    const QString pluginsDir = PluginInstaller::userPluginsDir();
    const QStringList leftovers = {
        QDir(pluginsDir).filePath(QStringLiteral(".incoming/org.test.crashedinstall")),
        QDir(pluginsDir).filePath(QStringLiteral(".removing/org.test.crashedremove")),
    };
    for (const QString& dir : leftovers) {
        QVERIFY(QDir().mkpath(dir));
        QFile file(QDir(dir).filePath(QStringLiteral("qgcplugin.json")));
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.close();
    }

    (void) PluginInstaller::applyPendingUpdates();

    for (const QString& dir : leftovers) {
        QVERIFY2(!QFileInfo::exists(dir), qPrintable(dir));
    }
}

void PluginInstallerTest::_installBundledRuntimeLibraryRejected_test()
{
    const QStringList runtimeEntries = {
        QStringLiteral("bin/windows-x64/QGCPluginAPI.dll"), QStringLiteral("bin/linux-x64/libQGCPluginAPI.so"), QStringLiteral("bin/linux-x64/libQGCPluginAPI.so.2"),
        QStringLiteral("bin/windows-x64/Qt6Core.dll"),      QStringLiteral("bin/linux-x64/libQt6Core.so.6"),
    };
    for (const QString& entry : runtimeEntries) {
        QMap<QString, QByteArray> entries;
        entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.bundledruntime"))).toJson();
        entries[entry] = QByteArrayLiteral("not a real library");
        const QString zipPath = _writeZip(QStringLiteral("bundledruntime.qgcplugin"), entries);
        QVERIFY(!zipPath.isEmpty());

        expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("bundles a runtime library"));
        const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
        verifyExpectedLogMessage();
        QVERIFY2(!result.success, qPrintable(entry));
    }

    // A plugin's own library is not a runtime library
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.ownlibrary"))).toJson();
    entries[QStringLiteral("bin/linux-x64/libOwnPlugin.so")] = QByteArrayLiteral("not a real library");
    const QString zipPath = _writeZip(QStringLiteral("ownlibrary.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    QVERIFY2(result.success, qPrintable(result.errorString));
}

void PluginInstallerTest::_installInternalTierZipRejectedPreExtraction_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_internalTierManifestJson(QStringLiteral("org.test.internalpkg"))).toJson();

    const QString zipPath = _writeZip(QStringLiteral("internal.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("tier internal cannot be packaged"));
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("internal")), qPrintable(result.errorString));

    // Rejected before extraction: nothing was written under the plugins dir.
    QVERIFY(!QDir(QDir(PluginInstaller::userPluginsDir()).filePath("org.test.internalpkg")).exists());
}

void PluginInstallerTest::_installBundledPluginApiDylibRejected_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.bundledapi"))).toJson();
    entries[QStringLiteral("bin/macos-universal/libQGCPluginAPI.2.dylib")] = QByteArrayLiteral("not a real dylib");

    const QString zipPath = _writeZip(QStringLiteral("bundledapi.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("bundles a runtime library"));
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("bundles a runtime")), qPrintable(result.errorString));

    QVERIFY(!QDir(QDir(PluginInstaller::userPluginsDir()).filePath("org.test.bundledapi")).exists());
}

void PluginInstallerTest::_installBundledQtFrameworkRejected_test()
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(_validManifestJson(QStringLiteral("org.test.bundledqt"))).toJson();
    entries[QStringLiteral("Frameworks/QtCore.framework/Versions/A/QtCore")] = QByteArrayLiteral("not a real framework");

    const QString zipPath = _writeZip(QStringLiteral("bundledqt.qgcplugin"), entries);
    QVERIFY(!zipPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("bundles a runtime library"));
    const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QVERIFY2(result.errorString.contains(QStringLiteral("bundles a runtime")), qPrintable(result.errorString));

    QVERIFY(!QDir(QDir(PluginInstaller::userPluginsDir()).filePath("org.test.bundledqt")).exists());
}

QString PluginInstallerTest::_writePackageZip(const QString& zipRelPath, const QJsonObject& manifestJson, const QString& markerName)
{
    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qgcplugin.json")] = QJsonDocument(manifestJson).toJson();
    entries[markerName] = markerName.toUtf8();
    return _writeZip(zipRelPath, entries);
}

QString PluginInstallerTest::_manifestVersionAt(const QString& packageDir)
{
    QFile manifestFile(QDir(packageDir).filePath(QStringLiteral("qgcplugin.json")));
    if (!manifestFile.open(QIODevice::ReadOnly)) {
        return QString();
    }
    return QJsonDocument::fromJson(manifestFile.readAll()).object()[QStringLiteral("version")].toString();
}

void PluginInstallerTest::_stageThenApplyReplacesPackage_test()
{
    const QString id = QStringLiteral("org.test.staged");
    const QString v1Zip = _writePackageZip(QStringLiteral("staged-v1.qgcplugin"), _validManifestJson(id, QStringLiteral("1.0.0")), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("staged-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);

    const PluginInstallResult staged = PluginInstaller::stageUpdate(id, v2Zip);
    QVERIFY2(staged.success, qPrintable(staged.errorString));
    QCOMPARE(staged.pluginId, id);

    // Staging leaves the installed package alone until the next start
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    const QString pendingDir = PluginInstaller::pendingUpdateDir(id);
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("1.0.0"));
    QCOMPARE(_manifestVersionAt(pendingDir), QStringLiteral("2.0.0"));

    const QList<PluginInstallResult> results = PluginInstaller::applyPendingUpdates();
    QCOMPARE(results.size(), 1);
    QVERIFY2(results.first().success, qPrintable(results.first().errorString));
    QCOMPARE(results.first().pluginId, id);

    // A whole replace: v1's own file is gone, nothing is left staged or set aside
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("2.0.0"));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/v2-only.txt")));
    QVERIFY(!QFile::exists(installedDir + QStringLiteral("/v1-only.txt")));
    QVERIFY(!QFileInfo::exists(pendingDir));
    QVERIFY(!QFileInfo::exists(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".previous/") + id)));

    // Nothing left to apply on the start after that
    QVERIFY(PluginInstaller::applyPendingUpdates().isEmpty());
}

void PluginInstallerTest::_stageUninstalledIdRefused_test()
{
    const QString id = QStringLiteral("org.test.notinstalled");
    const QString zipPath = _writePackageZip(QStringLiteral("notinstalled.qgcplugin"), _validManifestJson(id), QStringLiteral("marker.txt"));
    QVERIFY(!zipPath.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("is not installed"));
    const PluginInstallResult result = PluginInstaller::stageUpdate(id, zipPath);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);

    // A fresh install is installFromFile()'s job; staging wrote nothing anywhere
    QVERIFY(!QFileInfo::exists(PluginInstaller::pendingUpdateDir(id)));
    QVERIFY(!QFileInfo::exists(QDir(PluginInstaller::userPluginsDir()).filePath(id)));
}

void PluginInstallerTest::_stageIncompatiblePackageRefused_test()
{
    const QString id = QStringLiteral("org.test.stageincompatible");
    const QString v1Zip = _writePackageZip(QStringLiteral("incompat-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    // Not a hostVersion range: a build with no tag has no host version and skips that check
    QJsonObject future = _validManifestJson(id, QStringLiteral("2.0.0"));
    future[QStringLiteral("qmlApiVersion")] = QGCPluginQmlApiLevel + 1;
    const QString v2Zip = _writePackageZip(QStringLiteral("incompat-v2.qgcplugin"), future, QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("the update cannot load"));
    const PluginInstallResult result = PluginInstaller::stageUpdate(id, v2Zip);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);

    QVERIFY(!QFileInfo::exists(PluginInstaller::pendingUpdateDir(id)));
    QCOMPARE(_manifestVersionAt(QDir(PluginInstaller::userPluginsDir()).filePath(id)), QStringLiteral("1.0.0"));
}

void PluginInstallerTest::_applyInvalidPendingKeepsOldPackage_test()
{
    const QString id = QStringLiteral("org.test.badpending");
    const QString v1Zip = _writePackageZip(QStringLiteral("badpending-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("badpending-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    QVERIFY(PluginInstaller::stageUpdate(id, v2Zip).success);

    // The staged copy is damaged on disk before the next start
    QFile pendingManifest(QDir(PluginInstaller::pendingUpdateDir(id)).filePath(QStringLiteral("qgcplugin.json")));
    QVERIFY(pendingManifest.open(QIODevice::WriteOnly | QIODevice::Truncate));
    pendingManifest.write("{ not json");
    pendingManifest.close();

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("not applied.*the staged update cannot load"));
    const QList<PluginInstallResult> results = PluginInstaller::applyPendingUpdates();
    verifyExpectedLogMessage();
    QCOMPARE(results.size(), 1);
    QVERIFY(!results.first().success);
    QCOMPARE(results.first().pluginId, id);

    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("1.0.0"));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/v1-only.txt")));
    QVERIFY(!QFile::exists(installedDir + QStringLiteral("/v2-only.txt")));

    // Refused once, not at every start
    QVERIFY(!QFileInfo::exists(PluginInstaller::pendingUpdateDir(id)));
    QVERIFY(PluginInstaller::applyPendingUpdates().isEmpty());
}

void PluginInstallerTest::_applyPendingIdMismatchKeepsOldPackage_test()
{
    // A staged directory whose manifest names another plugin must not install over this one
    const QString id = QStringLiteral("org.test.mismatch");
    const QString v1Zip = _writePackageZip(QStringLiteral("mismatch-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("mismatch-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    QVERIFY(PluginInstaller::stageUpdate(id, v2Zip).success);

    QFile pendingManifest(QDir(PluginInstaller::pendingUpdateDir(id)).filePath(QStringLiteral("qgcplugin.json")));
    QVERIFY(pendingManifest.open(QIODevice::WriteOnly | QIODevice::Truncate));
    pendingManifest.write(QJsonDocument(_validManifestJson(QStringLiteral("org.test.other"), QStringLiteral("2.0.0"))).toJson());
    pendingManifest.close();

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("declares id 'org.test.other'"));
    const QList<PluginInstallResult> results = PluginInstaller::applyPendingUpdates();
    verifyExpectedLogMessage();
    QCOMPARE(results.size(), 1);
    QVERIFY(!results.first().success);

    QCOMPARE(_manifestVersionAt(QDir(PluginInstaller::userPluginsDir()).filePath(id)), QStringLiteral("1.0.0"));
    QVERIFY(!QFileInfo::exists(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral("org.test.other"))));
    QVERIFY(!QFileInfo::exists(PluginInstaller::pendingUpdateDir(id)));
}

void PluginInstallerTest::_applyFailedMoveKeepsOldPackage_test()
{
    if (const QString reason = PackageMoveBlocker::unsupportedReason(); !reason.isEmpty()) {
        QSKIP(qPrintable(reason));
    }

    const QString id = QStringLiteral("org.test.lockedmove");
    const QString v1Zip = _writePackageZip(QStringLiteral("locked-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("locked-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    QVERIFY(PluginInstaller::stageUpdate(id, v2Zip).success);

    // The installed package is renamed aside, and then the staged one cannot follow: the
    // failure between the two renames.
    const QString pendingDir = PluginInstaller::pendingUpdateDir(id);
    PackageMoveBlocker blocker(pendingDir);
    QVERIFY(blocker.isBlocking());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("not applied.*could not move the update into place.*kept for the next start"));
    const QList<PluginInstallResult> results = PluginInstaller::applyPendingUpdates();
    verifyExpectedLogMessage();
    QCOMPARE(results.size(), 1);
    QVERIFY(!results.first().success);
    // This message, and not "could not move the installed package aside", is what says
    // the first rename happened and the old package had to be put back.
    QVERIFY2(results.first().errorString == QStringLiteral("could not move the update into place"), qPrintable(results.first().errorString));

    // The old package is back in place and whole
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("1.0.0"));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/v1-only.txt")));
    QVERIFY(!QFile::exists(installedDir + QStringLiteral("/v2-only.txt")));
    QVERIFY(!QFileInfo::exists(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".previous/") + id)));

    // The staged update is kept whole for the next start
    QCOMPARE(_manifestVersionAt(pendingDir), QStringLiteral("2.0.0"));
    QVERIFY(QFile::exists(pendingDir + QStringLiteral("/v2-only.txt")));

    // Once the block is gone, the next start applies it
    blocker.release();
    const QList<PluginInstallResult> retried = PluginInstaller::applyPendingUpdates();
    QCOMPARE(retried.size(), 1);
    QVERIFY2(retried.first().success, qPrintable(retried.first().errorString));
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("2.0.0"));
    QVERIFY(!QFile::exists(installedDir + QStringLiteral("/v1-only.txt")));
    QVERIFY(!QFileInfo::exists(pendingDir));
}

void PluginInstallerTest::_applyFailedSetAsideKeepsStagedUpdate_test()
{
    if (const QString reason = PackageMoveBlocker::unsupportedReason(); !reason.isEmpty()) {
        QSKIP(qPrintable(reason));
    }

    const QString id = QStringLiteral("org.test.lockedinstalled");
    const QString v1Zip = _writePackageZip(QStringLiteral("lockedinstalled-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("lockedinstalled-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    QVERIFY(PluginInstaller::stageUpdate(id, v2Zip).success);

    // The set-aside directory exists already, so the first rename is the first write the
    // apply makes to the plugins directory, and it fails.
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    QVERIFY(QDir().mkpath(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".previous"))));
    PackageMoveBlocker blocker(installedDir);
    QVERIFY(blocker.isBlocking());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("not applied.*could not move the installed package aside.*kept for the next start"));
    const QList<PluginInstallResult> results = PluginInstaller::applyPendingUpdates();
    verifyExpectedLogMessage();
    QCOMPARE(results.size(), 1);
    QVERIFY(!results.first().success);
    QVERIFY2(results.first().errorString == QStringLiteral("could not move the installed package aside"), qPrintable(results.first().errorString));

    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("1.0.0"));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/v1-only.txt")));
    const QString pendingDir = PluginInstaller::pendingUpdateDir(id);
    QCOMPARE(_manifestVersionAt(pendingDir), QStringLiteral("2.0.0"));

    blocker.release();
    const QList<PluginInstallResult> retried = PluginInstaller::applyPendingUpdates();
    QCOMPARE(retried.size(), 1);
    QVERIFY2(retried.first().success, qPrintable(retried.first().errorString));
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("2.0.0"));
    QVERIFY(QFile::exists(installedDir + QStringLiteral("/v2-only.txt")));
    QVERIFY(!QFileInfo::exists(pendingDir));
}

void PluginInstallerTest::_applyFinishesInterruptedSwap_test()
{
    const QString id = QStringLiteral("org.test.interrupted");
    const QString v1Zip = _writePackageZip(QStringLiteral("interrupted-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("interrupted-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    QVERIFY(PluginInstaller::stageUpdate(id, v2Zip).success);

    // A run killed between the two renames: the old package is aside, nothing in its place
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    const QString previousDir = QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".previous/") + id);
    QVERIFY(QDir().mkpath(QFileInfo(previousDir).absolutePath()));
    QVERIFY(QDir().rename(installedDir, previousDir));

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("after an interrupted update"));
    const QList<PluginInstallResult> results = PluginInstaller::applyPendingUpdates();
    verifyExpectedLogMessage();
    QCOMPARE(results.size(), 1);
    QVERIFY2(results.first().success, qPrintable(results.first().errorString));
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("2.0.0"));
    QVERIFY(!QFileInfo::exists(previousDir));
}

void PluginInstallerTest::_applyUnfinishedRestoreKeepsStagedUpdate_test()
{
    if (const QString reason = PackageMoveBlocker::unsupportedReason(); !reason.isEmpty()) {
        QSKIP(qPrintable(reason));
    }

    const QString id = QStringLiteral("org.test.unrestored");
    const QString v1Zip = _writePackageZip(QStringLiteral("unrestored-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("unrestored-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    QVERIFY(PluginInstaller::stageUpdate(id, v2Zip).success);

    // An earlier apply moved the old package aside, could not move the update in, and could
    // not put the old package back. The restore at this start fails too.
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    const QString previousDir = QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".previous/") + id);
    QVERIFY(QDir().mkpath(QFileInfo(previousDir).absolutePath()));
    QVERIFY(QDir().rename(installedDir, previousDir));
    PackageMoveBlocker blocker(previousDir);
    QVERIFY(blocker.isBlocking());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("Could not restore"));
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("not applied.*could not be restored.*kept for the next start"));
    const QList<PluginInstallResult> results = PluginInstaller::applyPendingUpdates();
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();
    QCOMPARE(results.size(), 1);
    QVERIFY(!results.first().success);

    // Neither the old package nor the update is lost
    const QString pendingDir = PluginInstaller::pendingUpdateDir(id);
    QCOMPARE(_manifestVersionAt(previousDir), QStringLiteral("1.0.0"));
    QCOMPARE(_manifestVersionAt(pendingDir), QStringLiteral("2.0.0"));
    QVERIFY(!QFileInfo::exists(installedDir));

    // Once the block is gone, the next start restores the old package and then applies the update
    blocker.release();
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("after an interrupted update"));
    const QList<PluginInstallResult> retried = PluginInstaller::applyPendingUpdates();
    verifyExpectedLogMessage();
    QCOMPARE(retried.size(), 1);
    QVERIFY2(retried.first().success, qPrintable(retried.first().errorString));
    QCOMPARE(_manifestVersionAt(installedDir), QStringLiteral("2.0.0"));
    QVERIFY(!QFileInfo::exists(pendingDir));
    QVERIFY(!QFileInfo::exists(previousDir));
}

void PluginInstallerTest::_scanIgnoresPendingContent_test()
{
    const QString id = QStringLiteral("org.test.scanpending");
    const QString v1Zip = _writePackageZip(QStringLiteral("scan-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("scan-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    QVERIFY(PluginInstaller::stageUpdate(id, v2Zip).success);

    // Also a staged package with no installed counterpart, written by hand
    const QString orphanDir = PluginInstaller::pendingUpdateDir(QStringLiteral("org.test.orphan"));
    QVERIFY(QDir().mkpath(orphanDir));
    QFile orphanManifest(QDir(orphanDir).filePath(QStringLiteral("qgcplugin.json")));
    QVERIFY(orphanManifest.open(QIODevice::WriteOnly | QIODevice::Truncate));
    orphanManifest.write(QJsonDocument(_validManifestJson(QStringLiteral("org.test.orphan"))).toJson());
    orphanManifest.close();

    // The scan finds the installed package and nothing staged
    const QList<PluginLoadInfo> found = QGCPluginLoader::inspectDirectories({PluginInstaller::userPluginsDir()});
    QCOMPARE(found.size(), 1);
    QCOMPARE(found.first().manifest.id, id);
    QCOMPARE(found.first().manifest.version.toString(), QStringLiteral("1.0.0"));
    QCOMPARE(found.first().packageDir, QDir(PluginInstaller::userPluginsDir()).filePath(id));
}

void PluginInstallerTest::_stageMismatchedIdRefused_test()
{
    // Asked to update one installed plugin, handed a package for another installed one
    const QString id = QStringLiteral("org.test.updatetarget");
    const QString otherId = QStringLiteral("org.test.otherinstalled");
    const QString targetZip = _writePackageZip(QStringLiteral("target-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("target-only.txt"));
    const QString otherZip = _writePackageZip(QStringLiteral("other-v1.qgcplugin"), _validManifestJson(otherId), QStringLiteral("other-v1-only.txt"));
    const QString otherV2Zip = _writePackageZip(QStringLiteral("other-v2.qgcplugin"), _validManifestJson(otherId, QStringLiteral("2.0.0")), QStringLiteral("other-v2-only.txt"));
    QVERIFY(!targetZip.isEmpty() && !otherZip.isEmpty() && !otherV2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(targetZip).success);
    QVERIFY(PluginInstaller::installFromFile(otherZip).success);

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("package declares id 'org.test.otherinstalled', not 'org.test.updatetarget'"));
    const PluginInstallResult result = PluginInstaller::stageUpdate(id, otherV2Zip);
    verifyExpectedLogMessage();
    QVERIFY(!result.success);
    QCOMPARE(result.pluginId, id);

    // Refused before extraction: nothing staged for either id
    QVERIFY(!QFileInfo::exists(PluginInstaller::pendingUpdateDir(id)));
    QVERIFY(!QFileInfo::exists(PluginInstaller::pendingUpdateDir(otherId)));
    QVERIFY(PluginInstaller::applyPendingUpdates().isEmpty());
    QCOMPARE(_manifestVersionAt(QDir(PluginInstaller::userPluginsDir()).filePath(otherId)), QStringLiteral("1.0.0"));
}

void PluginInstallerTest::_applyWithNothingInstalledDiscards_test()
{
    // The plugin went away after its update was staged (a remove whose discard failed,
    // or a hand delete). The update must not install it again.
    const QString id = QStringLiteral("org.test.removedafterstage");
    const QString v1Zip = _writePackageZip(QStringLiteral("removed-v1.qgcplugin"), _validManifestJson(id), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("removed-v2.qgcplugin"), _validManifestJson(id, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    QVERIFY(PluginInstaller::stageUpdate(id, v2Zip).success);
    const QString installedDir = QDir(PluginInstaller::userPluginsDir()).filePath(id);
    QVERIFY(QDir(installedDir).removeRecursively());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("not applied.*is not installed"));
    const QList<PluginInstallResult> results = PluginInstaller::applyPendingUpdates();
    verifyExpectedLogMessage();
    QCOMPARE(results.size(), 1);
    QVERIFY(!results.first().success);

    QVERIFY(!QFileInfo::exists(installedDir));
    QVERIFY(!QFileInfo::exists(PluginInstaller::pendingUpdateDir(id)));
}

void PluginInstallerTest::_installUnsafeIdRejected_test()
{
    // A staged update that a manual install with id ".pending" would otherwise delete
    const QString stagedId = QStringLiteral("org.test.keepstaged");
    const QString v1Zip = _writePackageZip(QStringLiteral("keep-v1.qgcplugin"), _validManifestJson(stagedId), QStringLiteral("v1-only.txt"));
    const QString v2Zip = _writePackageZip(QStringLiteral("keep-v2.qgcplugin"), _validManifestJson(stagedId, QStringLiteral("2.0.0")), QStringLiteral("v2-only.txt"));
    QVERIFY(!v1Zip.isEmpty() && !v2Zip.isEmpty());
    QVERIFY(PluginInstaller::installFromFile(v1Zip).success);
    QVERIFY(PluginInstaller::stageUpdate(stagedId, v2Zip).success);

    // A file beside the plugins directory, which an id of ".." would otherwise reach
    const QString besidePlugins = QFileInfo(PluginInstaller::userPluginsDir()).absolutePath();
    QFile sentinel(QDir(besidePlugins).filePath(QStringLiteral("unsafe-id-sentinel.txt")));
    QVERIFY(sentinel.open(QIODevice::WriteOnly | QIODevice::Truncate));
    sentinel.write("keep");
    sentinel.close();

    const QStringList unsafeIds = {QStringLiteral(".."), QStringLiteral(".pending"), QStringLiteral(".previous")};
    for (const QString& unsafeId : unsafeIds) {
        const QString zipPath = _writePackageZip(QStringLiteral("unsafe-id.qgcplugin"), _validManifestJson(unsafeId), QStringLiteral("payload.txt"));
        QVERIFY(!zipPath.isEmpty());

        expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("cannot name a package directory"));
        const PluginInstallResult result = PluginInstaller::installFromFile(zipPath);
        verifyExpectedLogMessage();
        QVERIFY2(!result.success, qPrintable(unsafeId));
    }

    QVERIFY(QFile::exists(sentinel.fileName()));
    QCOMPARE(_manifestVersionAt(PluginInstaller::pendingUpdateDir(stagedId)), QStringLiteral("2.0.0"));
    QVERIFY(!QFile::exists(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral(".pending/payload.txt"))));
    QVERIFY(QFile::remove(sentinel.fileName()));
}

void PluginInstallerTest::_readManifestRunsInstallChecks_test()
{
    // A caller checks a package through this before it installs it, so it must reject
    // what an install rejects, with the same reason, and write nothing.
    const QString goodZip = _writePackageZip(QStringLiteral("readmanifest.qgcplugin"), _validManifestJson(QStringLiteral("org.test.read")), QStringLiteral("marker.txt"));
    QVERIFY(!goodZip.isEmpty());
    QString error;
    const PluginManifest manifest = PluginInstaller::readManifest(goodZip, &error);
    QCOMPARE(manifest.id, QStringLiteral("org.test.read"));
    QCOMPARE(manifest.version, QVersionNumber(1, 0, 0));
    QVERIFY(error.isEmpty());

    QMap<QString, QByteArray> entries;
    entries[QStringLiteral("qml/View.qml")] = QByteArrayLiteral("import QtQuick\nItem {}\n");
    const QString manifestless = _writeZip(QStringLiteral("readmanifest-none.qgcplugin"), entries);
    QVERIFY(!manifestless.isEmpty());

    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("archive does not contain qgcplugin.json at its root"));
    QVERIFY(PluginInstaller::readManifest(manifestless, &error).id.isEmpty());
    verifyExpectedLogMessage();
    expectLogMessage("PluginSystem.PluginInstaller", QtWarningMsg, QRegularExpression("archive does not contain qgcplugin.json at its root"));
    const PluginInstallResult install = PluginInstaller::installFromFile(manifestless);
    verifyExpectedLogMessage();
    QVERIFY(!install.success);
    QCOMPARE(error, install.errorString);
    QVERIFY(!QFileInfo::exists(QDir(PluginInstaller::userPluginsDir()).filePath(QStringLiteral("org.test.read"))));
}

UT_REGISTER_TEST(PluginInstallerTest, TestLabel::Unit)
