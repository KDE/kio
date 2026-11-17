/*
    SPDX-FileCopyrightText: 2000-2002 Stephan Kulow <coolo@kde.org>
    SPDX-FileCopyrightText: 2000-2002 David Faure <faure@kde.org>
    SPDX-FileCopyrightText: 2000-2002 Waldo Bastian <bastian@kde.org>
    SPDX-FileCopyrightText: 2006 Allan Sandfeld Jensen <sandfeld@kde.org>
    SPDX-FileCopyrightText: 2007 Thiago Macieira <thiago@kde.org>
    SPDX-FileCopyrightText: 2023 Harald Sitter <sitter@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include "file.h"

#include <QStorageInfo>

#include "../../utils_p.h"
#include "batchcopypackets_p.h"
#include "kioglobal_p.h"

#include <cerrno>
#ifndef Q_OS_WIN
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <utime.h>
#endif

#include <QCoreApplication>
#include <QDate>
#include <QTemporaryFile>
#ifdef Q_OS_WIN
#include <QDir>
#include <QFileInfo>
#endif

#include <KLocalizedString>
#include <KShell>
#include <QDataStream>
#include <QDebug>
#include <QHostInfo>
#include <QMimeDatabase>
#include <QStandardPaths>
#include <kmountpoint.h>

#include <ioworker_defaults.h>
#include <kdirnotify.h>
#include <workerfactory.h>

Q_LOGGING_CATEGORY(KIO_FILE, "kf.kio.workers.file")

class KIOPluginFactory : public KIO::WorkerFactory
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.kde.kio.worker.file" FILE "file.json")

public:
    std::unique_ptr<KIO::WorkerBase> createWorker(const QByteArray &pool, const QByteArray &app) override
    {
        return std::make_unique<FileProtocol>(pool, app);
    }
};

using namespace KIO;

static constexpr int s_maxIPCSize = 1024 * 32;

static QString readLogFile(const QByteArray &_filename);

extern "C" Q_DECL_EXPORT int kdemain(int argc, char **argv)
{
    QCoreApplication app(argc, argv); // needed for QSocketNotifier
    app.setApplicationName(QStringLiteral("kio_file"));

    if (argc != 4) {
        fprintf(stderr, "Usage: kio_file protocol domain-socket1 domain-socket2\n");
        exit(-1);
    }

    FileProtocol worker(argv[2], argv[3]);

    // Make sure the first qDebug is after the worker ctor (which sets a SIGPIPE handler)
    // This is useful in case kdeinit was autostarted by another app, which then exited and closed fd2
    // (e.g. ctest does that, or closing the terminal window would do that)
    // qDebug() << "Starting" << getpid();

    worker.dispatchLoop();

    // qDebug() << "Done";
    return 0;
}

static QFile::Permissions modeToQFilePermissions(int mode)
{
    QFile::Permissions perms;
    if (mode & S_IRUSR) {
        perms |= QFile::ReadOwner;
    }
    if (mode & S_IWUSR) {
        perms |= QFile::WriteOwner;
    }
    if (mode & S_IXUSR) {
        perms |= QFile::ExeOwner;
    }
    if (mode & S_IRGRP) {
        perms |= QFile::ReadGroup;
    }
    if (mode & S_IWGRP) {
        perms |= QFile::WriteGroup;
    }
    if (mode & S_IXGRP) {
        perms |= QFile::ExeGroup;
    }
    if (mode & S_IROTH) {
        perms |= QFile::ReadOther;
    }
    if (mode & S_IWOTH) {
        perms |= QFile::WriteOther;
    }
    if (mode & S_IXOTH) {
        perms |= QFile::ExeOther;
    }

    return perms;
}

FileProtocol::FileProtocol(const QByteArray &pool, const QByteArray &app)
    : KIO::WorkerBase(QByteArrayLiteral("file"), pool, app)
    , mFile(nullptr)
{
    testMode = !qEnvironmentVariableIsEmpty("KIOWORKER_FILE_ENABLE_TESTMODE");
}

FileProtocol::~FileProtocol()
{
}

bool FileProtocol::isLocalFileSameHost(const QUrl &url)
{
    if (!url.isLocalFile()) {
        return false;
    }

    const QString host = url.host();
    if (host.isEmpty() || host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0) {
        return true;
    }

    return host.compare(QHostInfo::localHostName(), Qt::CaseInsensitive) == 0;
}

QUrl FileProtocol::localFileWithoutHostname(const QUrl &url)
{
#ifndef Q_OS_WIN
    // On Unix a file:// URL never has a meaningful authority; a host, if present,
    // only names the local machine (RFC 8089). Drop it so QUrl::toLocalFile()
    // yields a plain local path instead of a UNC-style //host/path.
    // On Windows file://host/share is a genuine UNC path, so leave it untouched.
    if (isLocalFileSameHost(url)) {
        return url.adjusted(QUrl::RemoveAuthority);
    }
#endif
    return url;
}

WorkerResult FileProtocol::chmod(const QUrl &_url, int permissions)
{
    const QUrl url = localFileWithoutHostname(_url);
    const QString path(url.toLocalFile());
    const QByteArray _path(QFile::encodeName(path));
#ifdef Q_OS_UNIX
    // QFile::Permissions does not support special attributes like sticky
    if (::chmod(_path.constData(), permissions) == -1 ||
#else
    if (!QFile::setPermissions(path, modeToQFilePermissions(permissions)) ||
#endif
        (setACL(_path.data(), permissions, false) == -1) ||
        /* if not a directory, cannot set default ACLs */
        (setACL(_path.data(), permissions, true) == -1 && errno != ENOTDIR)) {
        return errnoFailure(errno, path, KIO::ERR_ACCESS_DENIED, KIO::ERR_CANNOT_CHMOD, "Could not change the permissions of");
    }

    return WorkerResult::pass();
}

#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD) || defined(Q_OS_HAIKU)
// The time of dateTime to the millisecond. tv_nsec stays positive for a time before 1970.
static timespec toTimespec(const QDateTime &dateTime)
{
    const qint64 msecs = dateTime.toMSecsSinceEpoch();
    qint64 secs = msecs / 1000;
    qint64 remainder = msecs % 1000;
    if (remainder < 0) {
        remainder += 1000;
        --secs;
    }
    return timespec{static_cast<time_t>(secs), static_cast<long>(remainder * 1000000)};
}
#endif

WorkerResult FileProtocol::setModificationTime(const QUrl &_url, const QDateTime &mtime)
{
    const QUrl url = localFileWithoutHostname(_url);
    const QString path(url.toLocalFile());
#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD) || defined(Q_OS_HAIKU)
    // UTIME_OMIT leaves the access time as it is, to the nanosecond.
    const struct timespec times[2] = {{0, UTIME_OMIT}, toTimespec(mtime)};
    if (::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, 0) != 0) {
        if (errno == ENOENT) {
            return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, path);
        }
        return errnoFailure(errno, path, KIO::ERR_ACCESS_DENIED, KIO::ERR_CANNOT_SETTIME, "Could not set the modification time of");
    }
#else
    QT_STATBUF statbuf;
    if (QT_LSTAT(QFile::encodeName(path).constData(), &statbuf) != 0) {
        return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, path);
    }
#ifdef Q_OS_WIN
    if (!setWindowsModificationTime(path, mtime)) {
        return WorkerResult::fail(KIO::ERR_CANNOT_SETTIME, path);
    }
#else
    struct utimbuf utbuf;
    utbuf.actime = statbuf.st_atime; // access time, unchanged
    utbuf.modtime = mtime.toSecsSinceEpoch(); // modification time
    if (::utime(QFile::encodeName(path).constData(), &utbuf) != 0) {
        return errnoFailure(errno, path, KIO::ERR_ACCESS_DENIED, KIO::ERR_CANNOT_SETTIME, "Could not set the modification time of");
    }
#endif
#endif
    return WorkerResult::pass();
}

WorkerResult errnoFailure(int error, const QString &path, KIO::Error accessDenied, KIO::Error otherError, const char *what)
{
#ifdef Q_OS_UNIX
    switch (error) {
    case EACCES:
    case EPERM:
    case EROFS:
        return WorkerResult::fail(accessDenied, path);
    case ENOSPC:
    case EDQUOT:
        return WorkerResult::fail(KIO::ERR_DISK_FULL, path);
    default:
        qCWarning(KIO_FILE) << what << path << ":" << strerror(error);
        break;
    }
#else
    Q_UNUSED(error)
    Q_UNUSED(accessDenied)
    Q_UNUSED(what)
#endif
    return WorkerResult::fail(otherError, path);
}

WorkerResult FileProtocol::mkdir(const QUrl &_url, int permissions)
{
    const QUrl url = localFileWithoutHostname(_url);
    const QString path(url.toLocalFile());

    // qDebug() << path << "permission=" << permissions;

    const QByteArray pathEncoded = QFile::encodeName(path);
    QT_STATBUF buff;
    if (QT_LSTAT(pathEncoded.constData(), &buff) == 0) {
        if (Utils::isDirMask(buff.st_mode)) {
            // qDebug() << "ERR_DIR_ALREADY_EXIST";
            return WorkerResult::fail(KIO::ERR_DIR_ALREADY_EXIST, path);
        }
        // A file or symlink is in the way: replace it with the directory only if requested (#151851).
        if (metaData(QStringLiteral("overwrite")) != QLatin1String("true")) {
            return WorkerResult::fail(KIO::ERR_FILE_ALREADY_EXIST, path);
        }
        if (!QFile::remove(path)) {
            qCWarning(KIO_FILE) << "Couldn't overwrite in mkdir. Error:" << errno;
            return WorkerResult::fail(KIO::ERR_FILE_ALREADY_EXIST, path);
        }
    }

#ifdef Q_OS_UNIX
    // Create the directory with the requested mode so it is never more permissive than asked, not
    // even in the window before fchmod() applies the exact bits below (mkdir()'s mode is only ever
    // narrowed by the umask, never widened).
    if (::mkdir(pathEncoded.constData(), permissions == -1 ? 0777 : permissions) != 0) {
        if (errno == ENOENT) {
            // The parent folder is missing.
            return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, QFileInfo(path).absolutePath());
        }
        if (errno == EPERM) {
            // The file system does not support folders.
            return WorkerResult::fail(KIO::ERR_CANNOT_MKDIR, path);
        }
        return errnoFailure(errno, path, KIO::ERR_WRITE_ACCESS_DENIED, KIO::ERR_CANNOT_MKDIR, "Could not create folder");
    }

    // Apply the exact permissions and ownership through a descriptor to the directory just created,
    // so the changes always land on that inode; fchmod() restores any bits the umask cleared above.
    // O_NOFOLLOW and O_DIRECTORY make the open fail if the entry has been replaced by a symlink or a
    // non-directory in the meantime.
    const int fd = QT_OPEN(pathEncoded.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd == -1) {
        return WorkerResult::fail(KIO::ERR_CANNOT_MKDIR, path);
    }

    if (permissions != -1 && ::fchmod(fd, permissions) < 0) {
        QT_CLOSE(fd);
        return WorkerResult::fail(KIO::ERR_CANNOT_CHMOD, path);
    }

    // preserve ownership
    bool uidOk;
    auto uid = metaData(QStringLiteral("uid")).toInt(&uidOk);
    bool gidOk;
    auto gid = metaData(QStringLiteral("gid")).toInt(&gidOk);
    if (uidOk || gidOk) {
        if (::fchown(fd, uid, gid) < 0) {
            qCWarning(KIO_FILE) << "Couldn't chown directory in mkdir, path:" << path << ". Error:" << errno;
        }
    }

#if HAVE_SYS_XATTR_H || HAVE_SYS_EXTATTR_H
    // The folder a copy creates takes the user attributes of its source, such as view properties or tags.
    // ACLs are left out: the new folder inherits them from its parent, as a new file does.
    const QString xattrSource = metaData(QStringLiteral("copy-xattrs-from"));
    if (!xattrSource.isEmpty()) {
        const int sourceFd = QT_OPEN(QFile::encodeName(xattrSource).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (sourceFd != -1) {
            copyXattrs(sourceFd, fd, XattrNamespaces::User);
            QT_CLOSE(sourceFd);
        }
    }
#endif

    QT_CLOSE(fd);
#else
    if (!QDir().mkdir(path)) {
        return WorkerResult::fail(KIO::ERR_CANNOT_MKDIR, path);
    }
    if (permissions != -1) {
        auto chmodResult = chmod(url, permissions);
        if (!chmodResult.success()) {
            return chmodResult;
        }
    }
#endif

    return WorkerResult::pass();
}

WorkerResult FileProtocol::redirect(const QUrl &url)
{
    QUrl redir(url);
    redir.setScheme(configValue(QStringLiteral("DefaultRemoteProtocol"), QStringLiteral("smb")));

    // if we would redirect into the Windows world, let's also check for the
    // DavWWWRoot "token" which in the Windows world tells win explorer to access
    // a webdav url
    // https://www.webdavsystem.com/server/access/windows
    const QLatin1String davRoot("/DavWWWRoot/");
    if ((redir.scheme() == QLatin1String("smb")) && redir.path().startsWith(davRoot)) {
        redir.setPath(redir.path().mid(davRoot.size() - 1)); // remove /DavWWWRoot
        redir.setScheme(QStringLiteral("webdav"));
    }

    redirection(redir);
    return WorkerResult::pass();
}

// The type from the name and the first 16 KiB, all that QMimeDatabase reads. The read happens
// outside its process-wide lock, which mimeTypeForFile() holds while it reads.
static QMimeType mimeTypeForOpenFile(QFile &file)
{
    Q_ASSERT(file.isReadable());
    return QMimeDatabase().mimeTypeForFileNameAndData(file.fileName(), file.peek(16384));
}

WorkerResult FileProtocol::get(const QUrl &_url)
{
    if (!isLocalFileSameHost(_url)) {
        return redirect(_url);
    }

    const QUrl url = localFileWithoutHostname(_url);
    const QString path(url.toLocalFile());
    QT_STATBUF buff;
    if (QT_STAT(QFile::encodeName(path).constData(), &buff) == -1) {
        if (errno == EACCES) {
            return WorkerResult::fail(KIO::ERR_ACCESS_DENIED, path);
        } else {
            return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, path);
        }
    }

    if (Utils::isDirMask(buff.st_mode)) {
        return WorkerResult::fail(KIO::ERR_IS_DIRECTORY, path);
    }
    if (!Utils::isRegFileMask(buff.st_mode)) {
        return WorkerResult::fail(KIO::ERR_CANNOT_OPEN_FOR_READING, path);
    }

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return errnoFailure(errno, path, KIO::ERR_ACCESS_DENIED, KIO::ERR_CANNOT_OPEN_FOR_READING, "Could not open for reading");
    }

#if HAVE_FADVISE
    // TODO check return code
    posix_fadvise(f.handle(), 0, 0, POSIX_FADV_SEQUENTIAL);
#endif

    // Determine the MIME type of the file to be retrieved, and emit it.
    // This is mandatory in all workers (for KRun/BrowserRun to work)
    mimeType(mimeTypeForOpenFile(f).name());
    // Emit total size AFTER the MIME type
    totalSize(buff.st_size);

    KIO::filesize_t processed_size = 0;

    QString resumeOffset = metaData(QStringLiteral("range-start"));
    if (resumeOffset.isEmpty()) {
        resumeOffset = metaData(QStringLiteral("resume")); // old name
    }
    if (!resumeOffset.isEmpty()) {
        bool ok;
        KIO::fileoffset_t offset = resumeOffset.toLongLong(&ok);
        if (ok && (offset > 0) && (offset < buff.st_size)) {
            if (f.seek(offset)) {
                canResume();
                processed_size = offset;
                // qDebug() << "Resume offset:" << KIO::number(offset);
            }
        }
    }

    QByteArray array;

    while (1) {
        if (wasKilled()) {
            return WorkerResult::pass();
        }
        // Read into an owned buffer so the in-process worker connection can hand it to the
        // application by reference, with no copy (see ThreadConnectionBackend).
        array = QByteArray(s_maxIPCSize, Qt::Uninitialized);
        int n = f.read(array.data(), s_maxIPCSize);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            f.close();
            return WorkerResult::fail(ERR_CANNOT_READ, path);
        }
        if (n == 0) {
            break; // Finished
        }

        array.resize(n);
        data(array);

        processed_size += n;
        processedSize(processed_size);

        // qDebug() << "Processed: " << KIO::number (processed_size);
    }

    data(QByteArray());

    f.close();

    processedSize(buff.st_size);
    return WorkerResult::pass();
}

KIO::StatDetails FileProtocol::getStatDetails()
{
    const QString statDetails = metaData(QStringLiteral("details"));
    return statDetails.isEmpty() ? KIO::StatDefaultDetails : static_cast<KIO::StatDetails>(statDetails.toInt());
}

WorkerResult FileProtocol::open(const QUrl &_url, QIODevice::OpenMode mode)
{
    // qDebug() << _url;

    const QUrl url = localFileWithoutHostname(_url);
    QString openPath = url.toLocalFile();
    QT_STATBUF buff;
    if (QT_STAT(QFile::encodeName(openPath).constData(), &buff) == -1) {
        if (errno == EACCES) {
            return WorkerResult::fail(KIO::ERR_ACCESS_DENIED, openPath);
        } else {
            return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, openPath);
        }
    }

    if (Utils::isDirMask(buff.st_mode)) {
        return WorkerResult::fail(KIO::ERR_IS_DIRECTORY, openPath);
    }
    if (!Utils::isRegFileMask(buff.st_mode)) {
        return WorkerResult::fail(KIO::ERR_CANNOT_OPEN_FOR_READING, openPath);
    }

    mFile = new QFile(openPath);
    if (!mFile->open(mode)) {
        if (mode & QIODevice::ReadOnly) {
            return errnoFailure(errno, openPath, KIO::ERR_ACCESS_DENIED, KIO::ERR_CANNOT_OPEN_FOR_READING, "Could not open for reading");
        }
        return errnoFailure(errno, openPath, KIO::ERR_WRITE_ACCESS_DENIED, KIO::ERR_CANNOT_OPEN_FOR_WRITING, "Could not open for writing");
    }
    // Determine the MIME type of the file to be retrieved, and emit it.
    // This is mandatory in all workers (for KRun/BrowserRun to work).
    // If we're not opening the file ReadOnly or ReadWrite, don't attempt to
    // read the file and send the MIME type.
    if (mode & QIODevice::ReadOnly) {
        mimeType(mimeTypeForOpenFile(*mFile).name());
    }

    totalSize(buff.st_size);
    position(0);

    return WorkerResult::pass();
}

WorkerResult FileProtocol::read(KIO::filesize_t bytes)
{
    // qDebug() << "File::open -- read";
    Q_ASSERT(mFile && mFile->isOpen());

    // Read into an owned buffer so the in-process worker connection can hand it to the
    // application by reference, with no copy (see ThreadConnectionBackend).
    QByteArray buffer(bytes, Qt::Uninitialized);

    qint64 bytesRead = mFile->read(buffer.data(), bytes);

    if (bytesRead == -1) {
        const auto fileName = mFile->fileName();
        qCWarning(KIO_FILE) << "Couldn't read. Error:" << mFile->errorString();
        closeWithoutFinish();
        return WorkerResult::fail(KIO::ERR_CANNOT_READ, fileName);
    } else {
        buffer.resize(bytesRead);
        data(buffer);
        return WorkerResult::pass();
    }
}

WorkerResult FileProtocol::write(const QByteArray &data)
{
    // qDebug() << "File::open -- write";
    Q_ASSERT(mFile && mFile->isWritable());

    qint64 bytesWritten = mFile->write(data);

    if (bytesWritten == -1) {
        if (mFile->error() == QFileDevice::ResourceError) { // disk full
            const auto fileName = mFile->fileName();
            closeWithoutFinish();
            return WorkerResult::fail(KIO::ERR_DISK_FULL, fileName);
        } else {
            const auto fileName = mFile->fileName();
            qCWarning(KIO_FILE) << "Couldn't write. Error:" << mFile->errorString();
            closeWithoutFinish();
            return WorkerResult::fail(KIO::ERR_CANNOT_WRITE, fileName);
        }
    } else {
        mFile->flush();
        written(bytesWritten);

        return WorkerResult::pass();
    }
}

KIO::WorkerResult FileProtocol::seek(KIO::filesize_t offset)
{
    // qDebug() << "File::open -- seek";
    Q_ASSERT(mFile && mFile->isOpen());

    if (mFile->seek(offset)) {
        position(offset);
        return WorkerResult::pass();
    } else {
        const auto fileName = mFile->fileName();
        closeWithoutFinish();
        return WorkerResult::fail(KIO::ERR_CANNOT_SEEK, fileName);
    }
}

KIO::WorkerResult FileProtocol::truncate(KIO::filesize_t length)
{
    Q_ASSERT(mFile && mFile->isOpen());

    if (mFile->resize(length)) {
        truncated(length);
        return WorkerResult::pass();
    } else {
        const auto fileName = mFile->fileName();
        closeWithoutFinish();
        return WorkerResult::fail(KIO::ERR_CANNOT_TRUNCATE, fileName);
    }
}

void FileProtocol::closeWithoutFinish()
{
    Q_ASSERT(mFile);

    delete mFile;
    mFile = nullptr;
}

bool FileProtocol::resultWasCancelled(KIO::WorkerResult result)
{
    int err = result.error();
    return err == KIO::ERR_USER_CANCELED || err == KIO::ERR_PRIVILEGE_NOT_REQUIRED;
}

KIO::WorkerResult FileProtocol::close()
{
    // qDebug() << "File::open -- close ";
    closeWithoutFinish();
    return WorkerResult::pass();
}

KIO::WorkerResult FileProtocol::put(const QUrl &_url, int _mode, KIO::JobFlags _flags)
{
    const QUrl url = localFileWithoutHostname(_url);
    const QString dest_orig = url.toLocalFile();

    // qDebug() << dest_orig << "mode=" << _mode;

    QString dest_part(dest_orig + QLatin1String(".part"));

    QT_STATBUF buff_orig;
    const bool bOrigExists = (QT_LSTAT(QFile::encodeName(dest_orig).constData(), &buff_orig) != -1);
    bool bPartExists = false;
    const bool bMarkPartial = configValue(QStringLiteral("MarkPartial"), true);

    if (bMarkPartial) {
        QT_STATBUF buff_part;
        bPartExists = (QT_LSTAT(QFile::encodeName(dest_part).constData(), &buff_part) != -1);

        if (bPartExists //
            && !(_flags & KIO::Resume) //
            && !(_flags & KIO::Overwrite) //
            && buff_part.st_size > 0 //
            && Utils::isRegFileMask(buff_part.st_mode) //
        ) {
            // qDebug() << "calling canResume with" << KIO::number(buff_part.st_size);

            // Maybe we can use this partial file for resuming
            // Tell about the size we have, and the app will tell us
            // if it's ok to resume or not.
            _flags |= canResume(buff_part.st_size) ? KIO::Resume : KIO::DefaultFlags;

            // qDebug() << "got answer" << (_flags & KIO::Resume);
        }
    }

    if (bOrigExists && !(_flags & KIO::Overwrite) && !(_flags & KIO::Resume)) {
        if (Utils::isDirMask(buff_orig.st_mode)) {
            return WorkerResult::fail(KIO::ERR_DIR_ALREADY_EXIST, dest_orig);
        } else {
            return WorkerResult::fail(KIO::ERR_FILE_ALREADY_EXIST, dest_orig);
        }
        return WorkerResult::pass();
    }

    // Don't change permissions of the original file
    if (bOrigExists && _mode == -1) {
        _mode = static_cast<int>(buff_orig.st_mode);
        // Make sure the value fit by casting it back. mode_t is possibly larger than int
        Q_ASSERT(static_cast<decltype(buff_orig.st_mode)>(_mode) == buff_orig.st_mode);
    }
#if !defined(Q_OS_WIN)
    uid_t owner = -1;
    gid_t group = -1;
    if (bOrigExists) {
        owner = buff_orig.st_uid;
        group = buff_orig.st_gid;
    }
#endif

    int result;
    int error = 0;
    QString dest;
    QFile f;
#ifndef Q_OS_WIN
    std::optional<DestinationWriteback> writeback;
#endif

    // Loop until we got 0 (end of data)
    do {
        QByteArray buffer;
        dataReq(); // Request for data
        result = readData(buffer);

        if (result >= 0) {
            if (dest.isEmpty()) {
                if (bMarkPartial) {
                    // qDebug() << "Appending .part extension to" << dest_orig;
                    dest = dest_part;
                    if (bPartExists && !(_flags & KIO::Resume)) {
                        // qDebug() << "Deleting partial file" << dest_part;
                        QFile::remove(dest_part);
                        // Catch errors when we try to open the file.
                    }
                } else {
                    dest = dest_orig;
                    if (bOrigExists && !(_flags & KIO::Resume)) {
                        // qDebug() << "Deleting destination file" << dest_orig;
                        QFile::remove(dest_orig);
                        // Catch errors when we try to open the file.
                    }
                }

                f.setFileName(dest);

                if ((_flags & KIO::Resume)) {
                    if (!f.open(QIODevice::ReadWrite | QIODevice::Append)) {
                        return errnoFailure(errno, dest, KIO::ERR_WRITE_ACCESS_DENIED, KIO::ERR_CANNOT_OPEN_FOR_WRITING, "Could not open for writing");
                    }
                } else {
                    if (!f.open(QIODevice::Truncate | QIODevice::WriteOnly)) {
                        return errnoFailure(errno, dest, KIO::ERR_WRITE_ACCESS_DENIED, KIO::ERR_CANNOT_OPEN_FOR_WRITING, "Could not open for writing");
                    }
                    if (_mode != -1) {
                        // WABA: Make sure that we keep writing permissions ourselves,
                        // otherwise we can be in for a surprise on NFS.
                        mode_t initialMode = _mode | S_IWUSR | S_IRUSR;
                        f.setPermissions(modeToQFilePermissions(initialMode));
                    }
                }
#ifndef Q_OS_WIN
                writeback.emplace(f.handle(), QFileInfo(dest).absolutePath(), [this] {
                    return wasKilled();
                });
#endif
            }

            if (f.write(buffer) == -1) {
                if (f.error() == QFile::ResourceError) { // disk full
                    error = KIO::ERR_DISK_FULL;
                    result = -2; // means: remove dest file
                } else {
                    qCWarning(KIO_FILE) << "Couldn't write. Error:" << f.errorString();
                    error = KIO::ERR_CANNOT_WRITE;
                }
            }
#ifndef Q_OS_WIN
            // The window writes back what reached the file, so the buffer of f is written first.
            if (error == 0 && writeback->isActive() && (!f.flush() || !writeback->advance(f.pos()))) {
                error = (errno == ENOSPC || errno == EDQUOT) ? KIO::ERR_DISK_FULL : KIO::ERR_CANNOT_WRITE;
                result = -1;
            }
#endif
        } else {
            qCWarning(KIO_FILE) << "readData() returned" << result;
            error = KIO::ERR_CANNOT_WRITE;
        }
    } while (result > 0);

    // An error occurred deal with it.
    if (result < 0) {
        // qDebug() << "Error during 'put'. Aborting.";

        if (f.isOpen()) {
            f.close();

            QT_STATBUF buff;
            if (QT_STAT(QFile::encodeName(dest).constData(), &buff) == 0) {
                if (buff.st_size < DEFAULT_MINIMUM_KEEP_SIZE) {
                    QFile::remove(dest);
                }
            }
        }
        return WorkerResult::fail(error, dest_orig);
    }

    if (!f.isOpen()) { // we got nothing to write out, so we never opened the file
        return WorkerResult::pass();
    }

    const QString mtimeStr = metaData(QStringLiteral("modified"));
    const QDateTime mtime = mtimeStr.isEmpty() ? QDateTime() : QDateTime::fromString(mtimeStr, Qt::ISODate);

#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD) || defined(Q_OS_HAIKU)
    // Owner, group and modification time go on the open file. The buffered data is written first,
    // so no later write changes the modification time. A flush error shows in f.error() after close.
    f.flush();
    if (bOrigExists && ::fchown(f.handle(), owner, group) < 0) {
        warning(i18nc("@info", "Could not change owner and group for\n%1", dest_orig));
    }
    if (mtime.isValid()) {
        // UTIME_OMIT leaves the access time as it is, to the nanosecond.
        const struct timespec times[2] = {{0, UTIME_OMIT}, toTimespec(mtime)};
        ::futimens(f.handle(), times);
    }
#endif

#ifndef Q_OS_WIN
    if (!f.flush() || !writeback->flushLargeFile(f.pos())) {
        return WorkerResult::fail((errno == ENOSPC || errno == EDQUOT) ? KIO::ERR_DISK_FULL : KIO::ERR_CANNOT_WRITE, dest_orig);
    }
#endif

    f.close();

    if (f.error() != QFile::NoError) {
        qCWarning(KIO_FILE) << "Error when closing file descriptor:" << f.errorString();
        return WorkerResult::fail(KIO::ERR_CANNOT_WRITE, dest_orig);
    }

    // after full download rename the file back to original name
    if (bMarkPartial) {
#ifdef Q_OS_WIN
        // QFile::rename() never overwrites the destination file unlike ::remove,
        // so we must remove it manually first
        if (_flags & KIO::Overwrite) {
            if (!QFile::remove(dest_orig)) {
                // qCWarning(KIO_FILE) << " Couldn't overwrite " << dest;
            }
        }
        const bool renamed = QFile::rename(dest, dest_orig);
#else
        // rename(2) replaces the destination in one step, so the destination stays in place until
        // the new content takes its name, and is kept when the rename fails.
        // QFile::rename() never overwrites the destination.
        const bool renamed = (_flags & KIO::Overwrite) ? ::rename(QFile::encodeName(dest).constData(), QFile::encodeName(dest_orig).constData()) == 0
                                                       : QFile::rename(dest, dest_orig);
#endif

        if (!renamed) {
            // qCWarning(KIO_FILE) << " Couldn't rename " << dest << " to " << dest_orig;
            return WorkerResult::fail(KIO::ERR_CANNOT_RENAME_PARTIAL, dest_orig);
        }
#ifdef WITH_QTDBUS
        org::kde::KDirNotify::emitFileRenamed(QUrl::fromLocalFile(dest), QUrl::fromLocalFile(dest_orig));
#endif
    }
#ifndef Q_OS_WIN
    writeback->flushFolder();
#endif

    // set final permissions
    if (_mode != -1 && !(_flags & KIO::Resume)) {
        if (!QFile::setPermissions(dest_orig, modeToQFilePermissions(_mode))) {
            // couldn't chmod. Eat the error if the filesystem apparently doesn't support it.
            warning(i18n("Could not change permissions for\n%1", dest_orig));
        }
    }

#if !defined(Q_OS_LINUX) && !defined(Q_OS_FREEBSD) && !defined(Q_OS_HAIKU)
    // set original owner and group
#if !defined(Q_OS_WIN)
    if (bOrigExists) {
        if (::chown(qUtf8Printable(dest_orig), owner, group) < 0) {
            warning(i18nc("@info", "Could not change owner and group for\n%1", dest_orig));
        }
    }
#endif

    // set modification time
    if (mtime.isValid()) {
#ifndef Q_OS_WIN
        QT_STATBUF dest_statbuf;
        if (QT_STAT(QFile::encodeName(dest_orig).constData(), &dest_statbuf) == 0) {
            struct timeval utbuf[2];
            // access time
            // The access time stays the same, cut to whole seconds.
            utbuf[0].tv_sec = dest_statbuf.st_atime;
            utbuf[0].tv_usec = 0;
            // modification time
            utbuf[1].tv_sec = mtime.toSecsSinceEpoch();
            utbuf[1].tv_usec = mtime.time().msec() * 1000;
            utimes(QFile::encodeName(dest_orig).constData(), utbuf);
        }
#else
        setWindowsModificationTime(dest_orig, mtime);
#endif
    }
#endif

#ifndef Q_OS_WIN
    if (writeback->isRemovable()) {
        // A file smaller than the window is still in the page cache. The job asks for the flush of
        // the folder once its last file is written.
        setMetaData(QStringLiteral("flush-destination"), QStringLiteral("true"));
    }
#endif

    // We have done our job => finish
    return WorkerResult::pass();
}

WorkerResult FileProtocol::special(const QByteArray &data)
{
    int tmp;
    QDataStream stream(data);

    stream >> tmp;
    switch (tmp) {
    case 1: {
        QString fstype;
        QString dev;
        QString point;
        qint8 iRo;

        stream >> iRo >> fstype >> dev >> point;

        bool ro = (iRo != 0);

        // qDebug() << "MOUNTING fstype=" << fstype << " dev=" << dev << " point=" << point << " ro=" << ro;
        return mount(ro, fstype.toLatin1().constData(), dev, point);
    }
    case 2: {
        QString point;
        stream >> point;
        return unmount(point);
    }
#ifndef Q_OS_WIN
    case 3: {
        QString folder;
        stream >> folder;
        return flushRemovableFolder(folder);
    }
#endif
    case KIO::BatchCopyCommand:
        return batchCopy(stream);
    default:
        break;
    }
    return WorkerResult::pass();
}

static QStringList fallbackSystemPath()
{
    return QStringList{
        QStringLiteral("/sbin"),
        QStringLiteral("/bin"),
    };
}

WorkerResult FileProtocol::mount(bool _ro, const char *_fstype, const QString &_dev, const QString &_point)
{
    // qDebug() << "fstype=" << _fstype;

    const QLatin1String label("LABEL=");
    const QLatin1String uuid("UUID=");
    QTemporaryFile tmpFile;
    tmpFile.setAutoRemove(false);
    if (!tmpFile.open()) {
        return WorkerResult::fail(KIO::ERR_CANNOT_OPEN_FOR_WRITING, i18n("Could not open temporary file"));
    }
    QByteArray tmpFileName = QFile::encodeName(tmpFile.fileName());
    QByteArray dev;
    if (_dev.startsWith(label)) { // turn LABEL=foo into -L foo (#71430)
        QString labelName = _dev.mid(label.size());
        dev = "-L " + QFile::encodeName(KShell::quoteArg(labelName)); // is it correct to assume same encoding as filesystem?
    } else if (_dev.startsWith(uuid)) { // and UUID=bar into -U bar
        QString uuidName = _dev.mid(uuid.size());
        dev = "-U " + QFile::encodeName(KShell::quoteArg(uuidName));
    } else {
        dev = QFile::encodeName(KShell::quoteArg(_dev)); // get those ready to be given to a shell
    }

    QByteArray point = QFile::encodeName(KShell::quoteArg(_point));
    bool fstype_empty = !_fstype || !*_fstype;
    QByteArray fstype = KShell::quoteArg(QString::fromLatin1(_fstype)).toLatin1(); // good guess
    QByteArray readonly = _ro ? "-r" : "";
    // TODO use libmount mnt_context_mount when available
    QByteArray mountProg = QStandardPaths::findExecutable(QStringLiteral("mount")).toLocal8Bit();
    if (mountProg.isEmpty()) {
        mountProg = QStandardPaths::findExecutable(QStringLiteral("mount"), fallbackSystemPath()).toLocal8Bit();
    }
    if (mountProg.isEmpty()) {
        return WorkerResult::fail(KIO::ERR_CANNOT_MOUNT, i18n("Could not find program \"mount\""));
    }

    // Two steps, in case mount doesn't like it when we pass all options
    for (int step = 0; step <= 1; step++) {
        QByteArray buffer = mountProg + ' ';
        // Mount using device only if no fstype nor mountpoint (KDE-1.x like)
        if (!dev.isEmpty() && _point.isEmpty() && fstype_empty) {
            buffer += dev;
        } else if (!_point.isEmpty() && dev.isEmpty() && fstype_empty) {
            // Mount using the mountpoint, if no fstype nor device (impossible in first step)
            buffer += point;
        } else if (!_point.isEmpty() && !dev.isEmpty() && fstype_empty) { // mount giving device + mountpoint but no fstype
            buffer += readonly + ' ' + dev + ' ' + point;
        } else { // mount giving device + mountpoint + fstype
            buffer += readonly + " -t " + fstype + ' ' + dev + ' ' + point;
        }
        if (fstype == "ext2" || fstype == "ext3" || fstype == "ext4") {
            buffer += " -o errors=remount-ro";
        }

        buffer += " 2>" + tmpFileName;
        // qDebug() << buffer;

        int mount_ret = system(buffer.constData());

        QString err = readLogFile(tmpFileName);
        if (err.isEmpty() && mount_ret == 0) {
            return WorkerResult::pass();
        } else {
            // Didn't work - or maybe we just got a warning
            KMountPoint::Ptr mp = KMountPoint::currentMountPoints().findByDevice(_dev);
            // Is the device mounted ?
            if (mp && mount_ret == 0) {
                // qDebug() << "mount got a warning:" << err;
                warning(err);
                return WorkerResult::pass();
            } else {
                if ((step == 0) && !_point.isEmpty()) {
                    // qDebug() << err;
                    // qDebug() << "Mounting with those options didn't work, trying with only mountpoint";
                    fstype = "";
                    fstype_empty = true;
                    dev = "";
                    // The reason for trying with only mountpoint (instead of
                    // only device) is that some people (hi Malte!) have the
                    // same device associated with two mountpoints
                    // for different fstypes, like /dev/fd0 /mnt/e2floppy and
                    // /dev/fd0 /mnt/dosfloppy.
                    // If the user has the same mountpoint associated with two
                    // different devices, well they shouldn't specify the
                    // mountpoint but just the device.
                } else {
                    return WorkerResult::fail(KIO::ERR_CANNOT_MOUNT, err);
                }
            }
        }
    }
    return WorkerResult::pass();
}

WorkerResult FileProtocol::unmount(const QString &_point)
{
    QByteArray buffer;

    QTemporaryFile tmpFile;
    tmpFile.setAutoRemove(false);
    if (!tmpFile.open()) {
        return WorkerResult::fail(KIO::ERR_CANNOT_OPEN_FOR_WRITING, i18n("Could not open temporary file"));
    }

    // TODO use libmount mnt_context_umount when available (avoids the needs for temp file)
    QByteArray umountProg = QStandardPaths::findExecutable(QStringLiteral("umount")).toLocal8Bit();
    if (umountProg.isEmpty()) {
        umountProg = QStandardPaths::findExecutable(QStringLiteral("umount"), fallbackSystemPath()).toLocal8Bit();
    }
    if (umountProg.isEmpty()) {
        return WorkerResult::fail(KIO::ERR_CANNOT_UNMOUNT, i18n("Could not find program \"umount\""));
    }

    QByteArray tmpFileName = QFile::encodeName(tmpFile.fileName());

    buffer = umountProg + ' ' + QFile::encodeName(KShell::quoteArg(_point)) + " 2>" + tmpFileName;
    system(buffer.constData());

    QString err = readLogFile(tmpFileName);
    if (err.isEmpty()) {
        return WorkerResult::pass();
    } else {
        return WorkerResult::fail(KIO::ERR_CANNOT_UNMOUNT, err);
    }
}

/*!***********************************
 *
 * Utilities
 *
 *************************************/

static QString readLogFile(const QByteArray &_filename)
{
    QString result;
    QFile file(QFile::decodeName(_filename));
    if (file.open(QIODevice::ReadOnly)) {
        result = QString::fromLocal8Bit(file.readAll());
    }
    (void)file.remove();
    return result;
}

// We could port this to KTempDir::removeDir but then we wouldn't be able to tell the user
// where exactly the deletion failed, in case of errors.
WorkerResult FileProtocol::fileSystemFreeSpace(const QUrl &_url)
{
    if (isLocalFileSameHost(_url)) {
        const QUrl url = localFileWithoutHostname(_url);
#ifdef Q_OS_WIN
        QStorageInfo storageInfo(url.toLocalFile());
        if (!storageInfo.isValid() || !storageInfo.isReady()) {
            return WorkerResult::fail(KIO::ERR_CANNOT_STAT, _url.url());
        }
        const qint64 total = storageInfo.bytesTotal();
        const qint64 available = storageInfo.bytesAvailable();
#else
        // statvfs reads the block counts only. It does not take the filesystem lock of exfat, which a
        // device busy writing back can hold for seconds.
        struct statvfs info;
        if (::statvfs(QFile::encodeName(url.toLocalFile()).constData(), &info) != 0) {
            return WorkerResult::fail(KIO::ERR_CANNOT_STAT, _url.url());
        }
        const quint64 total = quint64(info.f_blocks) * info.f_frsize;
        const quint64 available = quint64(info.f_bavail) * info.f_frsize;
#endif
        setMetaData(QStringLiteral("total"), QString::number(total));
        setMetaData(QStringLiteral("available"), QString::number(available));

        return WorkerResult::pass();
    } else {
        return WorkerResult::fail(KIO::ERR_UNSUPPORTED_PROTOCOL, _url.url());
    }
}

// needed for JSON file embedding
#include "file.moc"

#include "moc_file.cpp"
