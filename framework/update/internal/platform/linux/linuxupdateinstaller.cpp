/*
 * SPDX-License-Identifier: GPL-3.0-only
 * MuseScore-CLA-applies
 *
 * MuseScore Studio
 * Music Composition & Notation
 *
 * Copyright (C) 2026 MuseScore Limited and others
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "linuxupdateinstaller.h"

#include <cstring>
#include <optional>
#include <unistd.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStringList>
#include <QTemporaryDir>
#include <QTextStream>

#include "../../../updateerrors.h"

#include "log.h"

using namespace muse;
using namespace muse::update;

static const QString HELPER_NAME("museupdater");

namespace {
//! An AppImage is an ELF executable with a marker in the bytes the ELF header
//! reserves for the OS ABI: "AI" followed by the AppImage format version.
//! Only type 2 is produced nowadays, and it is what we publish.
constexpr int APPIMAGE_HEADER_SIZE = 11;
constexpr char APPIMAGE_TYPE_2 = 0x02;

bool isAppImageFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        LOGE() << "failed to open for reading: " << path;
        return false;
    }

    char header[APPIMAGE_HEADER_SIZE] = { 0 };
    if (file.read(header, APPIMAGE_HEADER_SIZE) != APPIMAGE_HEADER_SIZE) {
        LOGE() << "file is too small to be an AppImage: " << path;
        return false;
    }

    static const char ELF_MAGIC[] = { 0x7f, 'E', 'L', 'F' };
    if (std::memcmp(header, ELF_MAGIC, sizeof(ELF_MAGIC)) != 0) {
        LOGE() << "not an ELF file: " << path;
        return false;
    }

    if (header[8] != 'A' || header[9] != 'I' || header[10] != APPIMAGE_TYPE_2) {
        LOGE() << "not a type 2 AppImage: " << path;
        return false;
    }

    return true;
}

bool isWritable(const QString& path)
{
    return ::access(path.toUtf8().constData(), W_OK) == 0;
}

struct AppImageIdentity {
    QString desktopFileName;
    QString wmClass;
};

QString readDesktopWmClass(const QString& desktopFilePath)
{
    QFile file(desktopFilePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return QString();
    }

    bool inDesktopEntry = false;
    QTextStream in(&file);
    while (!in.atEnd()) {
        const QString line = in.readLine().trimmed();
        if (line.isEmpty() || line.startsWith('#')) {
            continue;
        }
        if (line.startsWith('[')) {
            inDesktopEntry = (line == "[Desktop Entry]");
            continue;
        }
        if (inDesktopEntry && line.startsWith("StartupWMClass=")) {
            return line.mid(static_cast<qsizetype>(std::strlen("StartupWMClass="))).trimmed();
        }
    }

    return QString();
}

std::optional<AppImageIdentity> readAppImageIdentityFromDir(const QString& rootDir)
{
    const QDir dir(rootDir);
    if (!dir.exists()) {
        return std::nullopt;
    }

    const QStringList rawEntries = dir.entryList({ "*.desktop" }, QDir::Files | QDir::System);
    QStringList entries;
    for (const QString& entry : rawEntries) {
        const QFileInfo info(dir.filePath(entry));
        if (info.isFile() || info.isSymLink()) {
            entries.append(entry);
        }
    }
    if (entries.size() != 1) {
        LOGE() << "expected exactly one root .desktop file in " << rootDir << ", found " << entries.size();
        return std::nullopt;
    }

    const QString desktopName = entries.first();
    return AppImageIdentity { desktopName, readDesktopWmClass(dir.filePath(desktopName)) };
}

bool runAppImageExtract(const QString& packagePath, const QString& workDir, const QString& pattern)
{
    QProcess process;
    process.setWorkingDirectory(workDir);

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove("APPDIR");
    env.remove("APPIMAGE");
    env.remove("ARGV0");
    process.setProcessEnvironment(env);

    process.start(packagePath, { "--appimage-extract", pattern });
    if (!process.waitForFinished(15000)) {
        LOGE() << "timed out extracting metadata from AppImage: " << packagePath;
        process.kill();
        process.waitForFinished(3000);
        return false;
    }

    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        LOGE() << "failed to extract metadata from AppImage: " << packagePath
               << ", exitCode=" << process.exitCode()
               << ", stderr=" << QString::fromUtf8(process.readAllStandardError()).trimmed();
        return false;
    }

    return true;
}

std::optional<AppImageIdentity> inspectStagedAppImageIdentity(const QString& packagePath)
{
    QTemporaryDir tempDir;
    if (!tempDir.isValid()) {
        LOGE() << "failed to create temporary directory for AppImage inspection";
        return std::nullopt;
    }

    if (!runAppImageExtract(packagePath, tempDir.path(), "*.desktop")) {
        return std::nullopt;
    }

    const QString rootDir = tempDir.path() + "/squashfs-root";
    auto identity = readAppImageIdentityFromDir(rootDir);
    if (!identity) {
        return std::nullopt;
    }

    // Some AppImages put a relative symlink at the root pointing into share/applications/.
    const QFileInfo desktopInfo(QDir(rootDir).filePath(identity->desktopFileName));
    if (identity->wmClass.isEmpty() && desktopInfo.isSymLink()) {
        QString target = QFile::symLinkTarget(desktopInfo.filePath());
        if (target.startsWith(rootDir + "/")) {
            target = target.mid(rootDir.size() + 1);
        }
        if (!target.isEmpty() && !QDir::isAbsolutePath(target) && runAppImageExtract(packagePath, tempDir.path(), target)) {
            identity->wmClass = readDesktopWmClass(desktopInfo.filePath());
        }
    }

    return identity;
}

bool verifyAppImageIdentity(const QString& packagePath)
{
    const QByteArray appDir = qgetenv("APPDIR");
    if (appDir.isEmpty()) {
        LOGE() << "APPDIR is not set; cannot verify running AppImage identity";
        return false;
    }

    const auto running = readAppImageIdentityFromDir(QFile::decodeName(appDir));
    if (!running) {
        LOGE() << "failed to read running AppImage identity from " << QFile::decodeName(appDir);
        return false;
    }

    const auto staged = inspectStagedAppImageIdentity(packagePath);
    if (!staged) {
        return false;
    }

    if (staged->desktopFileName != running->desktopFileName) {
        LOGE() << "refusing to swap AppImage with mismatched desktop entry: running="
               << running->desktopFileName << ", staged=" << staged->desktopFileName;
        return false;
    }

    if (!running->wmClass.isEmpty() && staged->wmClass != running->wmClass) {
        LOGE() << "refusing to swap AppImage with mismatched StartupWMClass: running="
               << running->wmClass << ", staged=" << staged->wmClass;
        return false;
    }

    return true;
}

//! Extract the executable path from a `.desktop` `Exec=` value (everything
//! before the first unquoted whitespace, stripping surrounding quotes).
QString desktopExecTarget(const QString& execValue)
{
    const QString trimmed = execValue.trimmed();
    if (trimmed.isEmpty()) {
        return QString();
    }

    if (trimmed.startsWith('"')) {
        const int endQuote = trimmed.indexOf('"', 1);
        return endQuote > 1 ? trimmed.mid(1, endQuote - 1) : QString();
    }

    int end = 0;
    while (end < trimmed.size() && !trimmed.at(end).isSpace()) {
        ++end;
    }

    return trimmed.left(end);
}

//! Whether `appImagePath` is integrated into `~/.local/share/applications` via
//! `portable-utils` (and not via an external tool like AppImageLauncher).
bool hasPortableUtilsDesktopIntegration(const QString& appImagePath)
{
    if (!QFileInfo::exists(QCoreApplication::applicationDirPath() + "/portable-utils")) {
        return false;
    }

    const QString appsDirPath = QDir::homePath() + "/.local/share/applications";
    const QDir appsDir(appsDirPath);
    if (!appsDir.exists()) {
        return false;
    }

    const QString canonicalTarget = QFileInfo(appImagePath).canonicalFilePath();
    const QStringList entries = appsDir.entryList({ "*.desktop" }, QDir::Files);
    for (const QString& entry : entries) {
        if (entry.startsWith("appimagekit_")) {
            continue;
        }

        const QString filePath = appsDir.filePath(entry);
        if (!isWritable(filePath)) {
            continue;
        }

        QFile file(filePath);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            continue;
        }

        QTextStream in(&file);
        while (!in.atEnd()) {
            const QString line = in.readLine().trimmed();
            if (!line.startsWith("Exec=")) {
                continue;
            }

            const QString execValue = line.mid(5).trimmed();
            if (execValue.startsWith(appImagePath)
                && (execValue.size() == appImagePath.size() || execValue.at(appImagePath.size()).isSpace())) {
                return true;
            }

            const QString execTarget = desktopExecTarget(execValue);
            if (execTarget.isEmpty()) {
                break;
            }

            if (execTarget == appImagePath || execTarget == canonicalTarget
                || QFileInfo(execTarget).canonicalFilePath() == canonicalTarget) {
                return true;
            }
            break;
        }
    }

    return false;
}
}

io::path_t LinuxUpdateInstaller::currentAppImagePath() const
{
    //! NOTE: Set by the AppImage runtime. Absent for every other way of running
    //! the application, none of which can be updated by replacing one file.
    const QByteArray appImage = qgetenv("APPIMAGE");
    if (appImage.isEmpty()) {
        return {};
    }

    const QFileInfo info(QFile::decodeName(appImage));
    if (!info.exists() || !info.isFile()) {
        return {};
    }

    return io::path_t(info.canonicalFilePath());
}

io::path_t LinuxUpdateInstaller::helperPath() const
{
    return io::path_t(QCoreApplication::applicationDirPath() + "/" + HELPER_NAME);
}

bool LinuxUpdateInstaller::isInPlaceUpdateSupported() const
{
    const QString appImage = currentAppImagePath().toQString();
    if (appImage.isEmpty()) {
        return false;
    }

    if (!QFileInfo::exists(helperPath().toQString())) {
        return false;
    }

    //! NOTE: Replacing the AppImage creates a new directory entry, so the
    //! containing directory has to be writable too - a writable file inside a
    //! read-only directory (a system-wide install) is not enough.
    if (!isWritable(appImage) || !isWritable(QFileInfo(appImage).absolutePath())) {
        return false;
    }

    return true;
}

RetVal<muse::io::path_t> LinuxUpdateInstaller::prepareUpdate(const muse::io::path_t& packagePath)
{
    const QString package = packagePath.toQString();
    if (!QFileInfo::exists(package)) {
        LOGE() << "update package does not exist: " << package;
        return RetVal<muse::io::path_t>(make_ret(Err::UnknownError));
    }

    // 1. The downloaded package replaces the running file as-is, so make sure it
    //    really is an AppImage before letting the helper move it into place.
    if (!isAppImageFile(package)) {
        LOGE() << "update package is not a valid AppImage: " << package;
        return RetVal<muse::io::path_t>(make_ret(Err::UnknownError));
    }

    // 2. The download has no executable bit; the swapped-in file must be
    //    runnable (and executable to inspect its embedded metadata below).
    const QFile::Permissions permissions
        = QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
          | QFile::ReadGroup | QFile::ExeGroup
          | QFile::ReadOther | QFile::ExeOther;

    if (!QFile::setPermissions(package, permissions)) {
        LOGE() << "failed to make update package executable: " << package;
        return RetVal<muse::io::path_t>(make_ret(Err::UnknownError));
    }

    // 3. Pin product identity (root .desktop ID and StartupWMClass) so a
    //    different product, major version, or channel cannot overwrite the
    //    running AppImage in place.
    if (!verifyAppImageIdentity(package)) {
        LOGE() << "update package failed AppImage identity check: " << package;
        return RetVal<muse::io::path_t>(make_ret(Err::UnknownError));
    }

    return RetVal<muse::io::path_t>::make_ok(packagePath);
}

Ret LinuxUpdateInstaller::finalizeUpdate(const muse::io::path_t& preparedPath, const InstallProgressUi&)
{
    const QString package = preparedPath.toQString();
    if (!QFileInfo::exists(package)) {
        LOGE() << "prepared update does not exist: " << package;
        return make_ret(Err::UnknownError);
    }

    const QString appImagePath = currentAppImagePath().toQString();
    if (appImagePath.isEmpty()) {
        LOGE() << "not running from an AppImage, cannot update in place";
        return make_ret(Ret::Code::NotSupported);
    }

    const QFile::Permissions permissions
        = QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
          | QFile::ReadGroup | QFile::ExeGroup
          | QFile::ReadOther | QFile::ExeOther;

    // 1. Copy the helper out of the AppImage. Its mount point disappears as soon
    //    as this process exits, which is exactly when the helper starts working.
    fileSystem()->makePath(configuration()->updateDataPath());

    const QString helperRun = configuration()->updateDataPath().toQString() + "/" + HELPER_NAME;
    QFile::remove(helperRun);
    if (!QFile::copy(helperPath().toQString(), helperRun)) {
        LOGE() << "failed to copy helper to " << helperRun;
        return make_ret(Err::UnknownError);
    }
    QFile::setPermissions(helperRun, permissions);

    // 2. Spawn the detached helper. It waits for us to quit, replaces the
    //    AppImage, refreshes desktop resources if integrated via portable-utils,
    //    and relaunches it.
    const QString logPath = configuration()->helperLogPath().toQString();
    QStringList args = {
        "--wait-pid", QString::number(QCoreApplication::applicationPid()),
        "--src", package,
        "--dst", appImagePath,
        "--relaunch", appImagePath,
        "--log", logPath
    };

    if (hasPortableUtilsDesktopIntegration(appImagePath)) {
        args << "--post-swap-arg" << "refresh-resources";
    }

    if (!QProcess::startDetached(helperRun, args)) {
        LOGE() << "failed to start update helper";
        return make_ret(Err::UnknownError);
    }

    LOGI() << "update helper started, will replace " << appImagePath << " after quit";
    return make_ok();
}
