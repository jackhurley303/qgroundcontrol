/****************************************************************************
 *
 * (c) 2009-2024 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#include "PluginInstaller.h"

#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonParseError>

#include "PluginManifest.h"
#include "QGCCompression.h"
#include "QGCLoggingCategory.h"
#include "QGCPluginLoader.h"

#if defined(Q_OS_MACOS)
#include <sys/xattr.h>
#endif

QGC_LOGGING_CATEGORY(PluginInstallerLog, "PluginSystem.PluginInstaller")

namespace {

constexpr const char* kManifestFileName = "qgcplugin.json";

// Staging directories under the user plugins directory. The scan only discovers direct
// children that carry qgcplugin.json, so packages one level below these are never loaded.
constexpr const char* kPendingDirName = ".pending";
constexpr const char* kPreviousDirName = ".previous";
constexpr const char* kIncomingDirName = ".incoming";
constexpr const char* kRemovingDirName = ".removing";

// Extraction ceiling for untrusted packages. A plugin is a binary plus QML and assets;
// anything past this is a decompression bomb, not a package. libarchive's own pre-check
// only compares the archive's *declared* sizes against free disk space, so a bomb sized
// just under it would otherwise fill the disk.
constexpr qint64 kMaxPackageBytes = 512LL * 1024 * 1024;

// Enough leading bytes for magic-number format detection.
constexpr qint64 kMagicBytesToRead = 512;

#if defined(Q_OS_MACOS)
constexpr const char* kQuarantineAttrName = "com.apple.quarantine";
#endif

// A zip entry name is safe to extract if, once its ".."/"." components are resolved,
// it stays inside the destination directory. Rejects absolute paths and any entry
// that would escape via "../" (zip-slip) — untrusted-content-in, so this is not optional.
bool isSafeEntryName(const QString& entryName)
{
    if (entryName.isEmpty() || QDir::isAbsolutePath(entryName)) {
        return false;
    }
    const QStringList parts = entryName.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    int depth = 0;
    for (const QString& part : parts) {
        if (part == QStringLiteral("..")) {
            --depth;
            if (depth < 0) {
                return false;
            }
        } else if (part != QStringLiteral(".")) {
            ++depth;
        }
    }
    return true;
}

// The first entry whose name would escape the destination directory, if any.
// QGCCompression skips such an entry with a warning and extracts the rest; an
// untrusted package that contains one is rejected outright instead.
bool findUnsafeEntry(const QStringList& entryNames, QString* offendingNameOut)
{
    for (const QString& entryName : entryNames) {
        if (!isSafeEntryName(entryName)) {
            if (offendingNameOut) {
                *offendingNameOut = entryName;
            }
            return true;
        }
    }
    return false;
}

// D12/04 §9: a package's sidecar manifest and bin/ binary are independently trusted
// (nothing re-validates one against the other at load time), so a package must not
// carry its own copy of the host's plugin ABI library or Qt itself — either would let
// installed content run a runtime the loader never checked. Entry names only; the
// archive isn't touched.
bool findBundledRuntimeEntry(const QStringList& entryNames, QString* offendingNameOut)
{
    for (const QString& entryName : entryNames) {
        const QStringList parts = entryName.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        for (const QString& part : parts) {
            // Case-insensitive: this is a name-pattern heuristic, not a code check, so a
            // trivially re-cased entry (e.g. "qtcore.framework") must not slip past it.
            // A shared library name per platform: .dylib, .dll, or .so with an optional version
            // suffix (libQt6Core.so.6).
            const bool isSharedLibrary = part.endsWith(QStringLiteral(".dylib"), Qt::CaseInsensitive) || part.endsWith(QStringLiteral(".dll"), Qt::CaseInsensitive) ||
                part.endsWith(QStringLiteral(".so"), Qt::CaseInsensitive) || part.contains(QStringLiteral(".so."), Qt::CaseInsensitive);
            const QString baseName = part.startsWith(QStringLiteral("lib"), Qt::CaseInsensitive) ? part.mid(3) : part;
            const bool isPluginApiLibrary = baseName.startsWith(QStringLiteral("QGCPluginAPI"), Qt::CaseInsensitive) && isSharedLibrary;
            const bool isQtRuntime =
                baseName.startsWith(QStringLiteral("Qt"), Qt::CaseInsensitive) && (part.endsWith(QStringLiteral(".framework"), Qt::CaseInsensitive) || isSharedLibrary);
            if (isPluginApiLibrary || isQtRuntime) {
                if (offendingNameOut) {
                    *offendingNameOut = entryName;
                }
                return true;
            }
        }
    }
    return false;
}

// The first listed entry with nothing on disk to show for it, if any. Directory entries
// (trailing '/') are skipped — parents are created implicitly for nested files, so their
// absence is not evidence of a failed extraction. A dangling symlink counts as present:
// it was extracted, whatever its target resolves to.
bool findMissingEntry(const QStringList& entryNames, const QString& destDir, QString* missingNameOut)
{
    const QDir dir(destDir);
    for (const QString& entryName : entryNames) {
        if (entryName.endsWith(QLatin1Char('/'))) {
            continue;
        }
        const QFileInfo info(dir.filePath(entryName));
        if (!info.exists() && !info.isSymLink()) {
            if (missingNameOut) {
                *missingNameOut = entryName;
            }
            return true;
        }
    }
    return false;
}

// A manifest id names a directory under the user plugins directory, so it must name
// exactly one child of it: no separators, and no leading '.', which also keeps it clear
// of "..", "." and the staging directories below.
bool isSafePackageId(const QString& pluginId)
{
    return !pluginId.isEmpty() && !pluginId.startsWith(QLatin1Char('.')) && !pluginId.contains(QLatin1Char('/')) && !pluginId.contains(QLatin1Char('\\'));
}

// Every archive check installFromFile() and stageUpdate() share, run before anything is
// extracted. Returns a manifest with an empty id on rejection, with the reason in errorOut.
PluginManifest readPackageManifest(const QString& zipPath, QStringList* entryNamesOut, QString* errorOut)
{
    // Entry names for the whole archive, read before anything is extracted. The manifest
    // lookup and both entry-name checks below work off this one list.
    const QStringList entryNames = QGCCompression::listArchive(zipPath, QGCCompression::Format::ZIP);
    if (entryNames.isEmpty()) {
        *errorOut = QStringLiteral("could not open '%1' as a zip archive").arg(zipPath);
        qCWarning(PluginInstallerLog) << *errorOut;
        return PluginManifest();
    }

    // The Format argument above only skips QGCCompression's own sniffing — the reader is
    // opened with every libarchive format enabled, so a tar/cpio/7z named .qgcplugin would
    // otherwise be extracted just as happily. Require a real zip: the other containers carry
    // entry types (hardlinks, device nodes) whose targets the name checks below cannot see,
    // and a hardlink's target is not confined to the destination directory.
    // Magic bytes rather than detectFormatFromFile(), which consults QMimeDatabase first
    // and can only answer ambiguously for a container whose entries are stored uncompressed.
    QFile archiveFile(zipPath);
    if (!archiveFile.open(QIODevice::ReadOnly) || QGCCompression::detectFormatFromData(archiveFile.read(kMagicBytesToRead)) != QGCCompression::Format::ZIP) {
        *errorOut = QStringLiteral("'%1' is not a zip archive").arg(zipPath);
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }
    archiveFile.close();

    // Cheap string-only rules first, so a hostile package is rejected before any of its
    // data is decompressed.
    QString offendingEntry;
    if (findUnsafeEntry(entryNames, &offendingEntry)) {
        *errorOut = QStringLiteral("archive entry '%1' has an unsafe path").arg(offendingEntry);
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }

    if (findBundledRuntimeEntry(entryNames, &offendingEntry)) {
        *errorOut = QStringLiteral(
                        "archive bundles a runtime library ('%1'); plugins must link the host's QGCPluginAPI/Qt, not "
                        "ship their own")
                        .arg(offendingEntry);
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }

    // Exactly one manifest. Zip allows duplicate names, and the reader answers a by-name
    // lookup with the first match while extraction writes every entry in order — so two
    // qgcplugin.json entries would mean validating one manifest and installing another.
    const qsizetype manifestCount = entryNames.count(QLatin1String(kManifestFileName));
    if (manifestCount == 0) {
        *errorOut = QStringLiteral("archive does not contain %1 at its root").arg(QString::fromLatin1(kManifestFileName));
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }
    if (manifestCount > 1) {
        *errorOut = QStringLiteral("archive contains %1 copies of %2").arg(manifestCount).arg(QString::fromLatin1(kManifestFileName));
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }

    // Reads qgcplugin.json's bytes straight out of the archive without extracting
    // anything else, so a malformed manifest is rejected before any file is written.
    const QByteArray manifestBytes = QGCCompression::extractFileData(zipPath, QString::fromLatin1(kManifestFileName), QGCCompression::Format::ZIP);
    if (manifestBytes.isEmpty()) {
        *errorOut = QStringLiteral("could not read %1 from archive").arg(QString::fromLatin1(kManifestFileName));
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(manifestBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        *errorOut = QStringLiteral("malformed %1: %2").arg(QString::fromLatin1(kManifestFileName), parseError.errorString());
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }

    QString manifestError;
    const PluginManifest manifest = PluginManifest::fromJson(doc.object(), &manifestError);
    if (manifest.id.isEmpty()) {
        *errorOut = QStringLiteral("invalid manifest: %1").arg(manifestError);
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }

    // The id becomes a directory name under the user plugins directory. Without this,
    // ".." would point the install at that directory's parent and ".pending" at the
    // staged updates, and the replace step below deletes whatever is there.
    if (!isSafePackageId(manifest.id)) {
        *errorOut = QStringLiteral("manifest id '%1' cannot name a package directory").arg(manifest.id);
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }

    if (manifest.tier == PluginManifest::Tier::HostPinned) {
        *errorOut = QStringLiteral("tier internal cannot be packaged (dev-loop only); use tier sdk for a distributable binary plugin");
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << *errorOut;
        return PluginManifest();
    }

    *entryNamesOut = entryNames;
    return manifest;
}

// Deletes the directory at path. A link to a directory (a symlink, or a junction on Windows)
// is removed itself, and its target is left alone. QFile::remove() unlinks it on Unix;
// Windows removes a directory link with QDir::rmdir().
bool removeDirectory(const QString& path)
{
    const QFileInfo info(path);
    if (info.isSymLink() || info.isJunction()) {
        return QFile::remove(path) || QDir().rmdir(path);
    }
    return QDir(path).removeRecursively();
}

// Extracts a package readPackageManifest() accepted into destDir, replacing whatever is
// there. On failure nothing is left at destDir.
bool extractPackage(const QString& zipPath, const QStringList& entryNames, const QString& destDir, QString* errorOut)
{
    // destDir is a staging directory, so anything there is an older staged copy: replace it.
    if (QDir(destDir).exists()) {
        qCDebug(PluginInstallerLog) << "Replacing staged copy at" << destDir;
        if (!removeDirectory(destDir)) {
            *errorOut = QStringLiteral("could not remove the staged copy at '%1'").arg(destDir);
            qCWarning(PluginInstallerLog) << *errorOut;
            return false;
        }
    }

    if (!QDir().mkpath(destDir)) {
        *errorOut = QStringLiteral("could not create '%1'").arg(destDir);
        qCWarning(PluginInstallerLog) << *errorOut;
        return false;
    }

    if (!QGCCompression::extractArchive(zipPath, destDir, QGCCompression::Format::ZIP, nullptr, kMaxPackageBytes)) {
        removeDirectory(destDir);
        *errorOut = QStringLiteral("could not extract '%1': %2").arg(zipPath, QGCCompression::lastErrorString());
        qCWarning(PluginInstallerLog) << "Extraction of" << zipPath << "failed -" << *errorOut;
        return false;
    }

    // Extraction reports success even when it silently skipped entries — an escaping
    // symlink and a name the listing pass read differently are both dropped with only a
    // warning — so confirm every listed entry actually landed. (It cannot catch an
    // archive whose headers stop early: the listing pass truncates at the same point, so
    // both agree on a short list. That needs QGCCompression itself to distinguish
    // ARCHIVE_EOF from ARCHIVE_FATAL.)
    QString offendingEntry;
    if (findMissingEntry(entryNames, destDir, &offendingEntry)) {
        removeDirectory(destDir);
        *errorOut = QStringLiteral("archive entry '%1' was not extracted").arg(offendingEntry);
        qCWarning(PluginInstallerLog) << "Extraction of" << zipPath << "failed -" << *errorOut;
        return false;
    }

    return true;
}

QString previousPackageDir(const QString& pluginsDir, const QString& pluginId)
{
    return QDir(pluginsDir).filePath(QStringLiteral("%1/%2").arg(QString::fromLatin1(kPreviousDirName), pluginId));
}

// Deletes a package directory. It is renamed to .removing/<removingName> first, because a rename
// happens whole or not at all and a delete in place could stop partway, for example at a loaded
// DLL on Windows. A copy the delete leaves behind goes at the next start. Returns false, with the
// directory whole, if the rename fails.
bool moveAsideAndDelete(const QString& pluginsDir, const QString& dir, const QString& removingName)
{
    const QString removingDir = QDir(pluginsDir).filePath(QStringLiteral("%1/%2").arg(QString::fromLatin1(kRemovingDirName), removingName));
    if ((QFileInfo::exists(removingDir) && !removeDirectory(removingDir)) || !QDir().mkpath(QFileInfo(removingDir).absolutePath()) || !QDir().rename(dir, removingDir)) {
        return false;
    }
    if (!removeDirectory(removingDir)) {
        qCWarning(PluginInstallerLog) << "Could not delete removed package" << removingDir;
    }
    return true;
}

// Moves the package at newDir to installedDir. An installed package there is renamed aside to
// previousDir first and deleted once the new one is in place. A directory rename happens
// whole or not at all, so when this fails the old package is complete at one of the two paths:
// at installedDir, or at previousDir if putting it back failed too. A delete in place could stop
// partway, for example at a loaded DLL on Windows. newDirName names newDir in the error.
bool movePackageIntoPlace(const QString& newDir, const QString& installedDir, const QString& previousDir, const QString& newDirName, QString* errorOut)
{
    const bool replacing = QFileInfo::exists(installedDir);
    if (replacing) {
        // A copy left at previousDir by an earlier swap is garbage, and a rename cannot land on it
        if (QFileInfo::exists(previousDir) && !removeDirectory(previousDir)) {
            *errorOut = QStringLiteral("could not delete '%1'").arg(previousDir);
            return false;
        }
        const QString previousRoot = QFileInfo(previousDir).absolutePath();
        if (!QDir().mkpath(previousRoot)) {
            *errorOut = QStringLiteral("could not create '%1'").arg(previousRoot);
            return false;
        }
        if (!QDir().rename(installedDir, previousDir)) {
            *errorOut = QStringLiteral("could not move the installed package aside");
            return false;
        }
    }

    if (!QDir().rename(newDir, installedDir)) {
        if (replacing && !QDir().rename(previousDir, installedDir)) {
            // finishInterruptedUpdates() retries the restore at the next start.
            *errorOut = QStringLiteral("could not move %1 into place, and the previous version is at '%2'").arg(newDirName, previousDir);
            return false;
        }
        *errorOut = QStringLiteral("could not move %1 into place").arg(newDirName);
        return false;
    }

    if (replacing && !removeDirectory(previousDir)) {
        qCWarning(PluginInstallerLog) << "Could not delete replaced package" << previousDir;
    }
    return true;
}

// A run killed between the two renames of an apply leaves the installed package under
// .previous and nothing in its place: put it back. A copy left there after a completed
// swap is only garbage, and so is anything left in .incoming or .removing.
void finishInterruptedUpdates(const QString& pluginsDir)
{
    for (const char* leftoverDirName : {kIncomingDirName, kRemovingDirName}) {
        const QDir leftoverRoot(QDir(pluginsDir).filePath(QString::fromLatin1(leftoverDirName)));
        for (const QString& name : leftoverRoot.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System)) {
            if (!removeDirectory(leftoverRoot.filePath(name))) {
                qCWarning(PluginInstallerLog) << "Could not delete" << leftoverRoot.filePath(name);
            }
        }
    }

    const QDir previousRoot(QDir(pluginsDir).filePath(QString::fromLatin1(kPreviousDirName)));
    const QStringList ids = previousRoot.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& pluginId : ids) {
        const QString previousDir = previousRoot.filePath(pluginId);
        const QString installedDir = QDir(pluginsDir).filePath(pluginId);
        if (QFileInfo::exists(installedDir)) {
            if (!removeDirectory(previousDir)) {
                qCWarning(PluginInstallerLog) << "Could not delete replaced package" << previousDir;
            }
        } else if (QDir().rename(previousDir, installedDir)) {
            qCWarning(PluginInstallerLog) << "Restored" << pluginId << "after an interrupted update";
        } else {
            qCWarning(PluginInstallerLog) << "Could not restore" << pluginId << "from" << previousDir;
        }
    }
}

PluginInstallResult applyPendingUpdate(const QString& pluginsDir, const QString& pluginId)
{
    PluginInstallResult result;
    result.pluginId = pluginId;

    const QString pendingDir = PluginInstaller::pendingUpdateDir(pluginId);
    const QString installedDir = QDir(pluginsDir).filePath(pluginId);
    const QString previousDir = previousPackageDir(pluginsDir, pluginId);

    // A staged copy that is not fit to install is discarded, so it is refused once and not at
    // every start.
    const auto fail = [&](const QString& error) {
        result.errorString = error;
        qCWarning(PluginInstallerLog) << "Update of" << pluginId << "not applied -" << error;
        if (!PluginInstaller::discardPendingUpdate(pluginId)) {
            qCWarning(PluginInstallerLog) << "Could not discard the staged update at" << pendingDir;
        }
        return result;
    };

    // A move can fail for a reason that goes away, such as a file another process holds open
    // on Windows. The staged copy is still good, so it stays for the next start to try again.
    const auto failKeepingUpdate = [&](const QString& error) {
        result.errorString = error;
        qCWarning(PluginInstallerLog) << "Update of" << pluginId << "not applied -" << error << "- the staged update is kept for the next start";
        return result;
    };

    if (pendingDir.isEmpty()) {
        return fail(QStringLiteral("'%1' is not a valid plugin id").arg(pluginId));
    }

    // An update replaces an installed package; it never installs one. A package still under
    // .previous is installed: finishInterruptedUpdates() could not put it back this start, and
    // tries again at the next one.
    if (!QFileInfo::exists(installedDir)) {
        if (QFileInfo::exists(previousDir)) {
            return failKeepingUpdate(QStringLiteral("the previous version could not be restored from '%1'").arg(previousDir));
        }
        return fail(QStringLiteral("'%1' is not installed, so there is nothing to update").arg(pluginId));
    }

    // The staged copy is re-inspected rather than trusted: it sat on disk since the
    // stage step, and only a package that would load may replace one that does.
    const PluginLoadInfo staged = QGCPluginLoader::inspectPackage(pendingDir);
    if (staged.state != PluginState::Discovered) {
        return fail(QStringLiteral("the staged update cannot load: %1").arg(staged.errorString));
    }
    if (staged.manifest.id != pluginId) {
        return fail(QStringLiteral("the staged update declares id '%1'").arg(staged.manifest.id));
    }

    QString moveError;
    if (!movePackageIntoPlace(pendingDir, installedDir, previousDir, QStringLiteral("the update"), &moveError)) {
        return failKeepingUpdate(moveError);
    }

    qCDebug(PluginInstallerLog) << "Applied staged update of" << pluginId << "to version" << staged.manifest.version;
    result.success = true;
    return result;
}

}  // namespace

PluginManifest PluginInstaller::readManifest(const QString& zipPath, QString* errorOut)
{
    QStringList entryNames;
    QString error;
    const PluginManifest manifest = readPackageManifest(zipPath, &entryNames, &error);
    if (manifest.id.isEmpty() && errorOut) {
        *errorOut = error;
    }
    return manifest;
}

QString PluginInstaller::userPluginsDir()
{
    const QStringList paths = QGCPluginLoader::defaultPluginPaths();
    return paths.isEmpty() ? QString() : paths.last();
}

QString PluginInstaller::pendingUpdateDir(const QString& pluginId)
{
    const QString pluginsDir = userPluginsDir();
    if (pluginsDir.isEmpty() || !isSafePackageId(pluginId)) {
        return QString();
    }
    return QDir(pluginsDir).filePath(QStringLiteral("%1/%2").arg(QString::fromLatin1(kPendingDirName), pluginId));
}

PluginInstallResult PluginInstaller::installFromFile(const QString& zipPath, const QStringList& installedIds)
{
    PluginInstallResult result;

    QStringList entryNames;
    const PluginManifest manifest = readPackageManifest(zipPath, &entryNames, &result.errorString);
    if (manifest.id.isEmpty()) {
        return result;
    }

    const QString pluginsDir = userPluginsDir();
    if (pluginsDir.isEmpty() || !QDir().mkpath(pluginsDir)) {
        result.errorString = QStringLiteral("could not create plugins directory");
        qCWarning(PluginInstallerLog) << result.errorString;
        return result;
    }

    // Extract beside the installed copy and swap only a complete package in, so a failed
    // reinstall leaves the old copy as it was.
    const QString destDir = QDir(pluginsDir).filePath(manifest.id);
    const bool destExists = QFileInfo::exists(destDir);
    if (destExists) {
        // A hand-dropped package can sit in a folder named after another plugin's id
        const QString occupantId = QGCPluginLoader::inspectPackage(destDir).manifest.id;
        if (!occupantId.isEmpty() && (occupantId != manifest.id)) {
            result.errorString = QStringLiteral("the folder '%1' holds another plugin, '%2'").arg(destDir, occupantId);
            qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << result.errorString;
            return result;
        }
    }

    const QString incomingDir = QDir(pluginsDir).filePath(QStringLiteral("%1/%2").arg(QString::fromLatin1(kIncomingDirName), manifest.id));
    if (!extractPackage(zipPath, entryNames, incomingDir, &result.errorString)) {
        return result;
    }

    // As in stageUpdate(): only a package that would load may replace an installed one
    if (destExists || installedIds.contains(manifest.id)) {
        const PluginLoadInfo incoming = QGCPluginLoader::inspectPackage(incomingDir);
        if (incoming.state != PluginState::Discovered) {
            removeDirectory(incomingDir);
            result.errorString = QStringLiteral("the new package cannot load, so the installed one was kept: %1").arg(incoming.errorString);
            qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << result.errorString;
            return result;
        }
    }

    if (!movePackageIntoPlace(incomingDir, destDir, previousPackageDir(pluginsDir, manifest.id), QStringLiteral("the new package"), &result.errorString)) {
        qCWarning(PluginInstallerLog) << "Install of" << manifest.id << "failed -" << result.errorString;
        removeDirectory(incomingDir);
        return result;
    }

    qCDebug(PluginInstallerLog) << "Installed" << manifest.id << "to" << destDir;
    result.success = true;
    result.pluginId = manifest.id;
    return result;
}

PluginInstallResult PluginInstaller::stageUpdate(const QString& pluginId, const QString& zipPath)
{
    PluginInstallResult result;
    result.pluginId = pluginId;

    QStringList entryNames;
    const PluginManifest manifest = readPackageManifest(zipPath, &entryNames, &result.errorString);
    if (manifest.id.isEmpty()) {
        return result;
    }

    // The caller's consent is for updating pluginId. A package declaring another id
    // would otherwise replace that plugin under this plugin's consent.
    if (manifest.id != pluginId) {
        result.errorString = QStringLiteral("package declares id '%1', not '%2'").arg(manifest.id, pluginId);
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << result.errorString;
        return result;
    }

    const QString pendingDir = pendingUpdateDir(manifest.id);
    if (pendingDir.isEmpty()) {
        result.errorString = QStringLiteral("'%1' is not a valid plugin id").arg(manifest.id);
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << result.errorString;
        return result;
    }

    // A fresh install activates at once through installFromFile(); only a package
    // already in place has a mapped binary to wait out.
    if (!QFileInfo::exists(QDir(userPluginsDir()).filePath(manifest.id))) {
        result.errorString = QStringLiteral("'%1' is not installed, so there is nothing to update").arg(manifest.id);
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << result.errorString;
        return result;
    }

    if (!extractPackage(zipPath, entryNames, pendingDir, &result.errorString)) {
        return result;
    }

    // Refuse now what applyPendingUpdates() would refuse at the next start, while the
    // user is still looking at the result.
    const PluginLoadInfo staged = QGCPluginLoader::inspectPackage(pendingDir);
    if (staged.state != PluginState::Discovered) {
        removeDirectory(pendingDir);
        result.errorString = QStringLiteral("the update cannot load: %1").arg(staged.errorString);
        qCWarning(PluginInstallerLog) << "Rejecting" << zipPath << "-" << result.errorString;
        return result;
    }

    qCDebug(PluginInstallerLog) << "Staged" << manifest.id << manifest.version << "at" << pendingDir;
    result.success = true;
    return result;
}

QList<PluginInstallResult> PluginInstaller::applyPendingUpdates()
{
    QList<PluginInstallResult> results;

    const QString pluginsDir = userPluginsDir();
    if (pluginsDir.isEmpty()) {
        return results;
    }

    finishInterruptedUpdates(pluginsDir);

    const QDir pendingRoot(QDir(pluginsDir).filePath(QString::fromLatin1(kPendingDirName)));
    const QStringList ids = pendingRoot.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString& pluginId : ids) {
        results.append(applyPendingUpdate(pluginsDir, pluginId));
    }
    return results;
}

bool PluginInstaller::discardPendingUpdate(const QString& pluginId)
{
    const QString pendingDir = pendingUpdateDir(pluginId);
    return pendingDir.isEmpty() || removeDirectory(pendingDir);
}

PluginInstallResult PluginInstaller::removePackage(const QString& packageDir)
{
    PluginInstallResult result;

    const QString pluginsDir = userPluginsDir();
    if (pluginsDir.isEmpty()) {
        result.errorString = QStringLiteral("no user plugins directory");
        return result;
    }

    // The path comes from a discovered record, so check it names one package and nothing
    // more: not the plugins directory, its parent, or a staging directory.
    const QFileInfo packageInfo(packageDir);
    if (packageDir.isEmpty() || (packageInfo.dir().absolutePath() != QDir(pluginsDir).absolutePath()) || !isSafePackageId(packageInfo.fileName())) {
        result.errorString = QStringLiteral("'%1' is not a package in the user plugins directory").arg(packageDir);
        qCWarning(PluginInstallerLog) << result.errorString;
        return result;
    }

    if (!packageInfo.isDir()) {
        result.errorString = QStringLiteral("no installed package at '%1'").arg(packageDir);
        qCWarning(PluginInstallerLog) << result.errorString;
        return result;
    }

    // A replaced version can still be under .previous. With the package gone, the next start
    // would take it for an interrupted update and restore it. A package id cannot start with a
    // dot, so the two names under .removing never clash.
    const QString previousDir = previousPackageDir(pluginsDir, packageInfo.fileName());
    if (QFileInfo::exists(previousDir) &&
        !moveAsideAndDelete(pluginsDir, previousDir, QStringLiteral("%1.%2").arg(QString::fromLatin1(kPreviousDirName), packageInfo.fileName()))) {
        result.errorString = QStringLiteral("could not remove '%1'").arg(previousDir);
        qCWarning(PluginInstallerLog) << result.errorString;
        return result;
    }

    // A link is removed, never followed: its target is outside the plugins directory.
    const bool isLink = packageInfo.isSymLink() || packageInfo.isJunction();
    if (!(isLink ? removeDirectory(packageDir) : moveAsideAndDelete(pluginsDir, packageDir, packageInfo.fileName()))) {
        result.errorString = QStringLiteral("could not remove '%1'").arg(packageDir);
        qCWarning(PluginInstallerLog) << result.errorString;
        return result;
    }

    qCDebug(PluginInstallerLog) << "Removed" << packageDir;
    result.success = true;
    return result;
}

#if defined(Q_OS_MACOS)

bool PluginInstaller::isFileQuarantined(const QString& filePath)
{
    return getxattr(filePath.toUtf8().constData(), kQuarantineAttrName, nullptr, 0, 0, 0) >= 0;
}

namespace {

bool stripQuarantineFromFile(const QString& filePath)
{
    const QByteArray path = filePath.toUtf8();
    if (getxattr(path.constData(), kQuarantineAttrName, nullptr, 0, 0, 0) < 0) {
        return true;  // not quarantined
    }
    if (removexattr(path.constData(), kQuarantineAttrName, 0) != 0) {
        qCWarning(PluginInstallerLog) << "Could not strip quarantine from" << filePath;
        return false;
    }
    return true;
}

}  // namespace

bool PluginInstaller::stripQuarantine(const QString& path)
{
    if (QFileInfo(path).isFile()) {
        return stripQuarantineFromFile(path);
    }

    bool allStripped = true;
    QDirIterator it(path, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        allStripped &= stripQuarantineFromFile(it.next());
    }
    return allStripped;
}

#endif
