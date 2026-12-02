/*
    SPDX-FileCopyrightText: 2000-2002 Stephan Kulow <coolo@kde.org>
    SPDX-FileCopyrightText: 2000-2002 David Faure <faure@kde.org>
    SPDX-FileCopyrightText: 2000-2002 Waldo Bastian <bastian@kde.org>
    SPDX-FileCopyrightText: 2006 Allan Sandfeld Jensen <sandfeld@kde.org>
    SPDX-FileCopyrightText: 2007 Thiago Macieira <thiago@kde.org>
    SPDX-FileCopyrightText: 2007 Christian Ehrlicher <ch.ehrlicher@gmx.de>
    SPDX-FileCopyrightText: 2021-2024 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include "file.h"
#include "stat_unix.h"

#include "config-kioworker-file.h"

#if HAVE_LIBURING
#include "file_unix_list_uring_p.h"
#endif

#include "../utils_p.h"

#if HAVE_POSIX_ACL
#include <../../aclhelpers_p.h>
#endif

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QMimeDatabase>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <qplatformdefs.h>

#include <KFileSystemType>
#include <KLocalizedString>
#include <KNetworkMounts>
#include <QDebug>
#include <kmountpoint.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <stdint.h>

#ifdef Q_OS_LINUX

#include <dirent.h>

#endif // Q_OS_LINUX

// sys/types.h must be included before unistd.h,
// and it needs to be included explicitly for FreeBSD
#include <sys/types.h>
#include <unistd.h>

#if HAVE_SYS_XATTR_H
#include <sys/xattr.h>
// BSD uses a different include
#elif HAVE_SYS_EXTATTR_H
#include <sys/types.h> // For FreeBSD, this must be before sys/extattr.h

#include <sys/extattr.h>
#endif

using namespace KIO;

static bool same_inode(const QT_STATBUF &src, const QT_STATBUF &dest)
{
    if (src.st_ino == dest.st_ino && src.st_dev == dest.st_dev) {
        return true;
    }

    return false;
}

#if HAVE_POSIX_ACL
bool FileProtocol::isExtendedACL(acl_t acl)
{
#ifdef Q_OS_FREEBSD
    // acl_equiv_mode_np() reports a plain access ACL as not equivalent to a mode.
    int trivial = 0;
    return acl_is_trivial_np(acl, &trivial) == 0 && !trivial;
#else
    return (ACLPortability::acl_equiv_mode(acl, nullptr) != 0);
#endif
}
#endif

static QMimeDatabase::MatchMode mimeMatchModeFor(const StatStruct &buf, const QString &fallbackPath)
{
    if (KNetworkMounts::self()->isSlowPath(fallbackPath)) {
        return QMimeDatabase::MatchExtension;
    }

#if HAVE_STATX_MNT_ID_UNIQUE
    if (buf.stx_mask & STATX_MNT_ID_UNIQUE) {
        const KMountPoint::Ptr mount = KMountPoint::currentMountPointForUniqueId(stat_mnt_id(buf));
        return mount && mount->isOnRemoteStorage() ? QMimeDatabase::MatchExtension : QMimeDatabase::MatchDefault;
    }
#else
    Q_UNUSED(buf);
#endif

    const KFileSystemType::Type fsType = KFileSystemType::fileSystemType(fallbackPath);
    const bool isSlowFs = fsType == KFileSystemType::Nfs || fsType == KFileSystemType::Smb;
    return isSlowFs ? QMimeDatabase::MatchExtension : QMimeDatabase::MatchDefault;
}

// QFile::decodeName, with one allocation. On Unix it is QString::fromLocal8Bit, which equals fromUtf8
// but allocates twice, and Apple systems also normalize the name, so they keep QFile::decodeName.
static QString decodeFileName(const char *name)
{
#ifdef Q_OS_DARWIN
    return QFile::decodeName(name);
#else
    return QString::fromUtf8(name);
#endif
}

// path is relative to dirFd, which is AT_FDCWD for an absolute path
static QByteArray readlinkToBuffer(const StatStruct &buf, int dirFd, const char *path)
{
    // Use readlink on Unix because symLinkTarget turns relative targets into absolute (#352927)
    size_t size = stat_size(buf);
    if (size > SIZE_MAX) {
        qCWarning(KIO_FILE) << "file size bigger than SIZE_MAX, too big for readlink use!" << path;
        return {};
    }
    size_t lowerBound = 256;
    size_t higherBound = 1024;
    size_t bufferSize = qBound(lowerBound, size + 1, higherBound);
    QByteArray linkTargetBuffer(bufferSize, Qt::Initialization::Uninitialized);
    while (true) {
        ssize_t n = readlinkat(dirFd, path, linkTargetBuffer.data(), bufferSize);
        if (n < 0 && errno != ERANGE) {
            /* On AIX 5L v5.3 and HP-UX 11i v2 04/09, readlink returns -1
               with errno == ERANGE if the buffer is too small.
               According to gnulib/lib/areadlink-with-size.c */
            qCWarning(KIO_FILE) << "readlink failed!" << path;
            return {};
        } else if (n > 0 && static_cast<size_t>(n) != bufferSize) {
            // the buffer was not filled in the last iteration
            // we are finished reading, break the loop
            linkTargetBuffer.truncate(n);
            break;
        }
        bufferSize *= 2;
        linkTargetBuffer.resize(bufferSize);
    }
    return linkTargetBuffer;
}

namespace
{
struct EntryStat {
    StatStruct buff;
    bool isSymLink = false;
    bool isBrokenSymLink = false;
    QByteArray linkTarget;
#if HAVE_POSIX_ACL
    QByteArray aclPath;
#endif
};
}

// Returns false when the entry cannot be listed.
// name is relative to dirFd, so a listing does not resolve the directory again for every entry.
// path is the absolute path of the same file.
static bool statEntry(int dirFd, const char *name, const QByteArray &path, KIO::StatDetails details, EntryStat &st)
{
    if (LSTATAT(dirFd, name, &st.buff, details) != 0) {
        // qCWarning(KIO_FILE) << "lstat didn't work on " << path.data();
        return false;
    }
    st.isSymLink = Utils::isLinkMask(stat_mode(st.buff));
#if HAVE_POSIX_ACL
    st.aclPath = path;
#else
    Q_UNUSED(path);
#endif
    if (st.isSymLink) {
        if (details & (KIO::StatBasic | KIO::StatResolveSymlink)) {
            st.linkTarget = readlinkToBuffer(st.buff, dirFd, name);
            if (st.linkTarget.isEmpty()) {
                return false;
            }
        }

        // A symlink
        if (details & KIO::StatResolveSymlink) {
            if (STATAT(dirFd, name, &st.buff, details) == -1) {
                st.isBrokenSymLink = true;
            } else {
#if HAVE_POSIX_ACL
                if (details & KIO::StatAcl) {
                    // valid symlink, will get the ACLs of the destination
                    st.aclPath = st.linkTarget;
                }
#endif
            }
        }
    }
    return true;
}

static void fillUDSEntry(const QString &filename, const EntryStat &st, UDSEntry &entry, KIO::StatDetails details, const QString &fullPath)
{
    int numberEntries = 0;
    int stringEntries = 0;
    if (details & KIO::StatBasic) {
        // access, type, size, and the filename. The link destination of a symlink is added
        // to these below.
        numberEntries += 3;
        stringEntries += 1;
    }
    if (details & KIO::StatUser) {
        // uid, gid
        numberEntries += 2;
    }
    if (details & KIO::StatTime) {
        // atime, mtime, btime
        numberEntries += 3;
        if ((details & KIO::StatTimeNsOffset) == KIO::StatTimeNsOffset) {
            // atime, mtime, btime ns offsets
            numberEntries += 3;
        }
    }
    // The acl fields are only filled in for a file that carries one, so they are not
    // reserved here either.

    if (details & KIO::StatInode) {
        // dev, inode
        numberEntries += 2;
    }
    if (details & KIO::StatSizeOnDisk) {
        numberEntries += 1;
    }
    if (details & KIO::StatMimeType) {
        // mimetype
        stringEntries += 1;
    }
#if HAVE_STATX_SUBVOL
    if (details & KIO::StatSubVolId) {
        numberEntries += 1;
    }
#endif
#if HAVE_STATX_MNT_ID_UNIQUE
    if (details & KIO::StatMountId) {
        numberEntries += 1;
    }
#endif
    const bool hasLinkDest = st.isSymLink && (details & (KIO::StatBasic | KIO::StatResolveSymlink));
    if (hasLinkDest) {
        // the link destination
        stringEntries += 1;
    }
    entry.reserveNumbers(numberEntries);
    entry.reserveStrings(stringEntries);

    if (details & KIO::StatBasic) {
        entry.fastInsert(KIO::UDSEntry::UDS_NAME, filename);
    }
    if (hasLinkDest) {
        entry.fastInsert(KIO::UDSEntry::UDS_LINK_DEST, decodeFileName(st.linkTarget.constData()));
    }

    const StatStruct &buff = st.buff;
    const bool isBrokenSymLink = st.isBrokenSymLink;
    mode_t type = 0;
    if (details & (KIO::StatBasic | KIO::StatAcl)) {
        mode_t access;
        signed long long size;
        if (isBrokenSymLink) {
            // It is a link pointing to nowhere
            type = S_IFMT - 1;
            access = S_IRWXU | S_IRWXG | S_IRWXO;
            size = 0LL;
        } else {
            type = stat_mode(buff) & S_IFMT; // extract file type
            access = stat_mode(buff) & 07777; // extract permissions
            size = stat_size(buff);
        }

        if (details & KIO::StatBasic) {
            entry.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, type);
            entry.fastInsert(KIO::UDSEntry::UDS_ACCESS, access);
            entry.fastInsert(KIO::UDSEntry::UDS_SIZE, size);
        }

#if HAVE_POSIX_ACL
        // The lookup follows a symlink, so on one whose target stat failed it can only fail too,
        // or hang again on a target that does not answer.
        if ((details & KIO::StatAcl) && !isBrokenSymLink) {
            /* Append an atom indicating whether the file has extended acl information
             * and if withACL is specified also one with the acl itself. If it's a directory
             * and it has a default ACL, also append that. */
            appendACLAtoms(st.aclPath, entry, type);
        }
#endif
    }

    if ((details & KIO::StatSizeOnDisk) && (isBrokenSymLink || stat_has_size_on_disk(buff))) {
        entry.fastInsert(KIO::UDSEntry::UDS_SIZE_ON_DISK, isBrokenSymLink ? 0LL : static_cast<long long>(stat_size_on_disk(buff)));
    }

    if (details & KIO::StatUser) {
        const auto uid = stat_uid(buff);
        const auto gid = stat_gid(buff);
        entry.fastInsert(KIO::UDSEntry::UDS_LOCAL_USER_ID, uid);
        entry.fastInsert(KIO::UDSEntry::UDS_LOCAL_GROUP_ID, gid);
    }

    if (details & KIO::StatTime) {
        entry.fastInsert(KIO::UDSEntry::UDS_MODIFICATION_TIME, stat_mtime(buff));
        entry.fastInsert(KIO::UDSEntry::UDS_ACCESS_TIME, stat_atime(buff));

        if ((details & KIO::StatTimeNsOffset) == KIO::StatTimeNsOffset) {
            entry.fastInsert(KIO::UDSEntry::UDS_MODIFICATION_TIME_NS_OFFSET, stat_mtime_ns(buff));
            entry.fastInsert(KIO::UDSEntry::UDS_ACCESS_TIME_NS_OFFSET, stat_atime_ns(buff));
        }

#ifdef st_birthtime
        /* For example FreeBSD's and NetBSD's stat contains a field for
         * the inode birth time: st_birthtime
         * This however only works on UFS and ZFS, and not, on say, NFS.
         * Instead of setting a bogus fallback like st_mtime, only use
         * it if it is greater than 0. */
        if (buff.st_birthtime > 0) {
            entry.fastInsert(KIO::UDSEntry::UDS_CREATION_TIME, buff.st_birthtime);

            if ((details & KIO::StatTimeNsOffset) == KIO::StatTimeNsOffset) {
                entry.fastInsert(KIO::UDSEntry::UDS_CREATION_TIME_NS_OFFSET, buff.st_birthtimespec.tv_nsec);
            }
        }

#elif defined __st_birthtime
        /* As above, but OpenBSD calls it slightly differently. */
        if (buff.__st_birthtime > 0) {
            entry.fastInsert(KIO::UDSEntry::UDS_CREATION_TIME, buff.__st_birthtime);

            if ((details & KIO::StatTimeNsOffset) == KIO::StatTimeNsOffset) {
                entry.fastInsert(KIO::UDSEntry::UDS_CREATION_TIME_NS_OFFSET, buff.__st_birthtimensec);
            }
        }

#elif HAVE_STATX
        /* And linux version using statx syscall */
        if (buff.stx_mask & STATX_BTIME) {
            entry.fastInsert(KIO::UDSEntry::UDS_CREATION_TIME, buff.stx_btime.tv_sec);

            if ((details & KIO::StatTimeNsOffset) == KIO::StatTimeNsOffset) {
                entry.fastInsert(KIO::UDSEntry::UDS_CREATION_TIME_NS_OFFSET, buff.stx_btime.tv_nsec);
            }
        }
#endif
    }

    if (details & KIO::StatInode) {
        entry.fastInsert(KIO::UDSEntry::UDS_DEVICE_ID, stat_dev(buff));
        entry.fastInsert(KIO::UDSEntry::UDS_INODE, stat_ino(buff));
    }

    if (details & KIO::StatMimeType) {
        if (type == 0 || type != S_IFDIR) {
            QMimeDatabase db;
            entry.fastInsert(KIO::UDSEntry::UDS_MIME_TYPE, db.mimeTypeForFile(fullPath, mimeMatchModeFor(buff, fullPath)).name());
        } else {
            // fast path for directories
            entry.fastInsert(KIO::UDSEntry::UDS_MIME_TYPE, QStringLiteral("inode/directory"));
        }
    }

#if HAVE_STATX_SUBVOL
    if (details & KIO::StatSubVolId) {
        entry.fastInsert(KIO::UDSEntry::UDS_SUBVOL_ID, stat_subvol(buff));
    }
#endif

#if HAVE_STATX_MNT_ID_UNIQUE
    // A kernel older than STATX_MNT_ID_UNIQUE puts the old mount id, which can be reused, in stx_mnt_id.
    if ((details & KIO::StatMountId) && (buff.stx_mask & STATX_MNT_ID_UNIQUE)) {
        entry.fastInsert(KIO::UDSEntry::UDS_MOUNT_ID, stat_mnt_id(buff));
    }
#endif
}

static bool
createUDSEntry(const QString &filename, int dirFd, const char *name, const QByteArray &path, UDSEntry &entry, KIO::StatDetails details, const QString &fullPath)
{
    assert(entry.count() == 0); // by contract :-)
    EntryStat st;
    if (!statEntry(dirFd, name, path, details, st)) {
        return false;
    }
    fillUDSEntry(filename, st, entry, details, fullPath);
    return true;
}

#if HAVE_SYS_XATTR_H
static bool isNtfsHidden(const QString &filename)
{
    constexpr auto attrName = "system.ntfs_attrib_be";
    const auto filenameEncoded = QFile::encodeName(filename);

    uint32_t intAttr = 0;
    constexpr size_t xattr_size = sizeof(intAttr);
    char strAttr[xattr_size];
#ifdef Q_OS_MACOS
    auto length = getxattr(filenameEncoded.data(), attrName, strAttr, xattr_size, 0, XATTR_NOFOLLOW);
#else
    auto length = getxattr(filenameEncoded.data(), attrName, strAttr, xattr_size);
#endif
    if (length <= 0) {
        return false;
    }

    char *c = strAttr;
    for (decltype(length) n = 0; n < length; ++n, ++c) {
        intAttr <<= 8;
        intAttr |= static_cast<uchar>(*c);
    }

    constexpr auto FILE_ATTRIBUTE_HIDDEN = 0x2u;
    return static_cast<bool>(intAttr & FILE_ATTRIBUTE_HIDDEN);
}
#endif

WorkerResult FileProtocol::listDir(const QUrl &url)
{
    if (!isLocalFileSameHost(url)) {
        QUrl redir(url);
        redir.setScheme(configValue(QStringLiteral("DefaultRemoteProtocol"), QStringLiteral("smb")));
        redirection(redir);
        // qDebug() << "redirecting to " << redir;
        return WorkerResult::pass();
    }
    if (!url.host().isEmpty()) {
        // Canonicalize file://localhost/path (or file://<thishost>/path) to
        // file:///path via a redirection, so the dir lister and the KFileItems
        // it builds don't keep the host. Otherwise QUrl::toLocalFile() yields a
        // bogus UNC path //host/path and files appear read-only. See BUG 483297.
        redirection(url.adjusted(QUrl::RemoveAuthority));
        return WorkerResult::pass();
    }
    const QString path(url.toLocalFile());
    const QByteArray _path(QFile::encodeName(path));
    DIR *dp = opendir(_path.data());
    if (dp == nullptr) {
        switch (errno) {
        case ENOENT:
            return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, path);
        case ENOTDIR:
            return WorkerResult::fail(KIO::ERR_IS_FILE, path);
#ifdef ENOMEDIUM
        case ENOMEDIUM:
            return WorkerResult::fail(ERR_WORKER_DEFINED, i18n("No media in device for %1", path));
#endif
        default:
            return WorkerResult::fail(KIO::ERR_CANNOT_ENTER_DIRECTORY, path);
            break;
        }
    }

    const QByteArray encodedBasePath = _path + '/';

    const KIO::StatDetails details = getStatDetails();
#if HAVE_SYS_XATTR_H && HAVE_DIRENT_D_TYPE
    // Only an NTFS mount has the hidden attribute: ntfs and ntfs3, or ntfs-3g, which mounts as fuseblk
    // or under a fuse type with ntfs in its name. The answer holds for the mount id it was looked up
    // with, 0 being the mount of the listed directory for entries that carry no UDS_MOUNT_ID.
    bool ntfsMountLookedUp = false;
    quint64 ntfsMountLookedUpId = 0;
    bool onNtfsMount = false;
    const auto isOnNtfsMount = [&](const UDSEntry &listedEntry) {
        const quint64 mountId = listedEntry.numberValue(KIO::UDSEntry::UDS_MOUNT_ID, 0);
        if (!ntfsMountLookedUp || mountId != ntfsMountLookedUpId) {
            const KMountPoint::Ptr mountPoint = mountId != 0 ? KMountPoint::currentMountPointForUniqueId(mountId) : KMountPoint::currentMountPointForPath(path);
            const QString mountType = mountPoint ? mountPoint->mountType() : QString();
            onNtfsMount = mountType == QLatin1String("fuseblk") || mountType.contains(QLatin1String("ntfs"));
            ntfsMountLookedUp = true;
            ntfsMountLookedUpId = mountId;
        }
        return onNtfsMount;
    };
#endif
    const auto markNtfsHidden = [&](UDSEntry &entry, unsigned char dType, const QString &fullPath) {
#if HAVE_SYS_XATTR_H && HAVE_DIRENT_D_TYPE
        if (isOnNtfsMount(entry) && isNtfsHidden(fullPath)) {
            bool ntfsHidden = true;

            // Bug 392913: NTFS root volume is always "hidden", ignore this
            if (dType == DT_DIR || dType == DT_UNKNOWN || dType == DT_LNK) {
                const QString fullFilePath = QDir(fullPath).canonicalPath();
                auto mountPoint = KMountPoint::currentMountPointForPath(fullFilePath);
                if (mountPoint && mountPoint->mountPoint() == fullFilePath) {
                    ntfsHidden = false;
                }
            }

            if (ntfsHidden) {
                entry.fastInsert(KIO::UDSEntry::UDS_HIDDEN, 1);
            }
        }
#else
        Q_UNUSED(entry);
        Q_UNUSED(dType);
        Q_UNUSED(fullPath);
#endif
    };

    // qDebug() << "========= LIST " << url << "details=" << details << " =========";

#if HAVE_LIBURING
    if (details != KIO::StatBasic) {
        if (UringStatQueue *queue = statQueue()) {
            const WorkerResult result = listQueued(*queue, dp, path, encodedBasePath, details, markNtfsHidden);
            closedir(dp);
            return result;
        }
    }
#endif

    QT_DIRENT *ep;
    while ((ep = QT_READDIR(dp)) != nullptr) {
        if (wasKilled()) {
            closedir(dp);
            return WorkerResult::pass();
        }

        UDSEntry entry;

        const QString filename = decodeFileName(ep->d_name);

        /*
         * details == 0 (if statement) is the fast code path.
         * We only get the file name and type. After that we emit
         * the result.
         *
         * The else statement is the slow path that requests all
         * file information in file.cpp. It executes a stat call
         * for every entry thus becoming slower.
         *
         */
        if (details == KIO::StatBasic) {
            // the type, then the name and the link destination of a symlink
            entry.reserveNumbers(1);
#if HAVE_DIRENT_D_TYPE
            entry.reserveStrings(ep->d_type == DT_LNK ? 2 : 1);
#else
            entry.reserveStrings(1);
#endif
            entry.fastInsert(KIO::UDSEntry::UDS_NAME, filename);
            mode_t type = 0;
#if HAVE_DIRENT_D_TYPE
            if (ep->d_type == DT_DIR) {
                type = S_IFDIR;
            } else if (ep->d_type == DT_LNK) {
                type = S_IFLNK;
            } else if (ep->d_type != DT_UNKNOWN) {
                type = S_IFREG;
            }
#endif
            // Without d_type, or on a filesystem that leaves it DT_UNKNOWN (XFS without ftype, some FUSE and
            // network filesystems), only a stat tells a directory from a file.
            if (type == 0) {
                StatStruct buff;
                if (LSTATAT(dirfd(dp), ep->d_name, &buff, KIO::StatBasic) == -1) {
                    continue;
                }
                type = stat_mode(buff) & S_IFMT;
            }
            entry.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, type == S_IFDIR ? S_IFDIR : S_IFREG);
            const bool isSymLink = type == S_IFLNK;
            if (isSymLink) {
                // for symlinks obey the UDSEntry contract and provide UDS_LINK_DEST
                // even if we don't know the link dest (and DeleteJob doesn't care...)
                entry.fastInsert(KIO::UDSEntry::UDS_LINK_DEST, QStringLiteral("Dummy Link Target"));
            }
            listEntry(std::move(entry));

        } else {
            // The path of the entry is only read for its ACL, and the full path only for its MIME type.
            QString fullPath;
            if (details & KIO::StatMimeType) {
                fullPath = Utils::slashAppended(path) + filename;
            }
            const QByteArray entryPath = (details & KIO::StatAcl) ? encodedBasePath + ep->d_name : QByteArray();
            if (createUDSEntry(filename, dirfd(dp), ep->d_name, entryPath, entry, details, fullPath)) {
#if HAVE_DIRENT_D_TYPE
                markNtfsHidden(entry, ep->d_type, fullPath);
#else
                markNtfsHidden(entry, 0, fullPath);
#endif
                listEntry(std::move(entry));
            }
        }
    }

    closedir(dp);

    return WorkerResult::pass();
}

#if HAVE_LIBURING
namespace
{
// A call's tag is (slot << 1) | QueuedCall.
enum QueuedCall : quint64 {
    LstatCall = 0,
    TargetCall = 1,
};

struct QueuedEntry {
    QByteArray name;
    unsigned char dType = 0;
    EntryStat st;
    bool listable = true;
};

int queueWindow()
{
    static const int window = [] {
        bool ok = false;
        const int value = qEnvironmentVariableIntValue("KIO_LIST_URING_WINDOW", &ok);
        return ok && value > 0 ? std::min(value, 64) : 32;
    }();
    return window;
}

// Past this many abandoned calls, each holding a kernel thread, listings go synchronous again.
constexpr int MaxStrandedCalls = 16;

// The same limits as SlaveBase::listEntry().
constexpr int MaxEntriesPerBatch = 200;
constexpr std::chrono::milliseconds MaxBatchTime{300};
}

UringStatQueue *FileProtocol::statQueue()
{
    if (!m_statQueueTried) {
        m_statQueueTried = true;
        m_statQueue = UringStatQueue::create();
    }
    if (m_statQueue && m_statQueue->stranded() > MaxStrandedCalls) {
        m_statQueue->wait(std::chrono::milliseconds(0), [](const UringStatQueue::Completion &) { });
        if (m_statQueue->stranded() > MaxStrandedCalls) {
            return nullptr;
        }
    }
    return m_statQueue.get();
}

WorkerResult FileProtocol::listQueued(UringStatQueue &queue,
                                      QT_DIR *dp,
                                      const QString &path,
                                      const QByteArray &encodedBasePath,
                                      KIO::StatDetails details,
                                      const std::function<void(UDSEntry &, unsigned char, const QString &)> &markHidden)
{
    const int dirFd = dirfd(dp);
    bool useQueue = queue.beginFolder(dirFd);
    const auto endFolder = qScopeGuard([&queue] {
        queue.endFolder();
    });

    const unsigned int mask = statxMask(details);

    UDSEntryList batch;
    QElapsedTimer batchAge;
    const auto sendBatchWhenDue = [&] {
        if (batch.size() > MaxEntriesPerBatch || (!batch.isEmpty() && std::chrono::milliseconds(batchAge.elapsed()) >= MaxBatchTime)) {
            listEntries(batch);
            batch.clear();
        }
    };

    const auto fullPathOf = [&](const QString &filename) {
        return (details & KIO::StatMimeType) ? Utils::slashAppended(path) + filename : QString();
    };
    bool listedDot = false;
    const auto addToBatch = [&](UDSEntry &&entry, unsigned char dType, const QString &fullPath) {
        markHidden(entry, dType, fullPath);
        if (!listedDot && (details & KIO::StatBasic) && entry.stringValue(KIO::UDSEntry::UDS_NAME) == QLatin1Char('.')) {
            listedDot = true;
        }
        if (batch.isEmpty()) {
            batchAge.start();
        }
        batch.append(std::move(entry));
    };
    const auto listHere = [&](const QByteArray &name, unsigned char dType) {
        const QString filename = decodeFileName(name.constData());
        const QString fullPath = fullPathOf(filename);
        const QByteArray entryPath = (details & KIO::StatAcl) ? encodedBasePath + name : QByteArray();
        UDSEntry entry;
        if (createUDSEntry(filename, dirFd, name.constData(), entryPath, entry, details, fullPath)) {
            addToBatch(std::move(entry), dType, fullPath);
        }
    };

    const int window = queueWindow();
    std::vector<QueuedEntry> slots(window);
    std::vector<int> freeSlots;
    freeSlots.reserve(window);
    for (int slot = window - 1; slot >= 0; --slot) {
        freeSlots.push_back(slot);
    }
    const auto tag = [](int slot, QueuedCall call) {
        return (quint64(slot) << 1) | call;
    };

    const auto finish = [&](int slot) {
        QueuedEntry &e = slots[slot];
        if (e.listable) {
            const QString filename = decodeFileName(e.name.constData());
            const QString fullPath = fullPathOf(filename);
            UDSEntry entry;
            fillUDSEntry(filename, e.st, entry, details, fullPath);
            addToBatch(std::move(entry), e.dType, fullPath);
        }
        freeSlots.push_back(slot);
    };

    const auto onCompletion = [&](const UringStatQueue::Completion &c) {
        const int slot = int(c.tag >> 1);
        QueuedEntry &e = slots[slot];
        switch (QueuedCall(c.tag & 1)) {
        case LstatCall:
            if (c.result < 0) {
                e.listable = false;
                finish(slot);
                return;
            }
            e.st.buff = *c.stx;
            e.st.isSymLink = Utils::isLinkMask(stat_mode(e.st.buff));
            if (e.st.isSymLink) {
                if (details & (KIO::StatBasic | KIO::StatResolveSymlink)) {
                    // readlink doesn't follow the link, so it can't hang on the target.
                    e.st.linkTarget = readlinkToBuffer(e.st.buff, dirFd, e.name.constData());
                    if (e.st.linkTarget.isEmpty()) {
                        e.listable = false;
                        finish(slot);
                        return;
                    }
                }
                if (details & KIO::StatResolveSymlink) {
                    if (queue.statx(tag(slot, TargetCall), e.name.constData(), AT_STATX_SYNC_AS_STAT, mask)) {
                        return;
                    }
                    if (STATAT(dirFd, e.name.constData(), &e.st.buff, details) == -1) {
                        e.st.isBrokenSymLink = true;
#if HAVE_POSIX_ACL
                    } else if (details & KIO::StatAcl) {
                        e.st.aclPath = e.st.linkTarget;
#endif
                    }
                }
            }
            finish(slot);
            return;
        case TargetCall:
            if (c.result < 0) {
                e.st.isBrokenSymLink = true;
            } else {
                e.st.buff = *c.stx;
#if HAVE_POSIX_ACL
                if (details & KIO::StatAcl) {
                    // valid symlink, will get the ACLs of the destination
                    e.st.aclPath = e.st.linkTarget;
                }
#endif
            }
            finish(slot);
            return;
        }
    };

    const auto start = [&](QT_DIRENT *ep) {
        const int slot = freeSlots.back();
        freeSlots.pop_back();
        QueuedEntry &e = slots[slot];
        e.name = ep->d_name;
#if HAVE_DIRENT_D_TYPE
        e.dType = ep->d_type;
#endif
        e.st = EntryStat();
#if HAVE_POSIX_ACL
        if (details & KIO::StatAcl) {
            e.st.aclPath = encodedBasePath + e.name;
        }
#endif
        e.listable = true;
        if (queue.statx(tag(slot, LstatCall), e.name.constData(), AT_SYMLINK_NOFOLLOW, mask)) {
            return;
        }
        freeSlots.push_back(slot);
        listHere(e.name, e.dType);
    };

    const auto inFlight = [&] {
        return window - int(freeSlots.size());
    };

    bool atEnd = false;
    while (!atEnd || inFlight() > 0) {
        while (!atEnd && !freeSlots.empty()) {
            if (wasKilled()) {
                return WorkerResult::pass();
            }
            QT_DIRENT *ep = QT_READDIR(dp);
            if (!ep) {
                atEnd = true;
                break;
            }
            if (useQueue) {
                start(ep);
            } else {
#if HAVE_DIRENT_D_TYPE
                listHere(QByteArray(ep->d_name), ep->d_type);
#else
                listHere(QByteArray(ep->d_name), 0);
#endif
            }
            sendBatchWhenDue();
        }
        if (inFlight() == 0) {
            continue;
        }
        auto timeout = MaxBatchTime;
        if (!batch.isEmpty()) {
            timeout = std::max(std::chrono::milliseconds(0), MaxBatchTime - std::chrono::milliseconds(batchAge.elapsed()));
        }
        if (!queue.wait(timeout, onCompletion)) {
            // io_uring failed: list the entries in flight, and the rest, synchronously.
            useQueue = false;
            for (int slot = 0; slot < window; ++slot) {
                if (std::find(freeSlots.cbegin(), freeSlots.cend(), slot) == freeSlots.cend()) {
                    listHere(slots[slot].name, slots[slot].dType);
                    freeSlots.push_back(slot);
                }
            }
        }
        sendBatchWhenDue();
        if (wasKilled()) {
            return WorkerResult::pass();
        }
    }
    if (!listedDot && !batch.isEmpty()) {
        // SlaveBase::finished() adds a "." if listEntry() saw none, so send the last entry through it.
        UDSEntry last = batch.takeLast();
        if (!batch.isEmpty()) {
            listEntries(batch);
        }
        listEntry(std::move(last));
    } else if (!batch.isEmpty()) {
        listEntries(batch);
    }
    return WorkerResult::pass();
}
#endif

WorkerResult FileProtocol::rename(const QUrl &_srcUrl, const QUrl &_destUrl, KIO::JobFlags _flags)
{
    char off_t_should_be_64_bits[sizeof(off_t) >= 8 ? 1 : -1];
    (void)off_t_should_be_64_bits;
    const QUrl srcUrl = localFileWithoutHostname(_srcUrl);
    const QUrl destUrl = localFileWithoutHostname(_destUrl);
    const QString src = srcUrl.toLocalFile();
    const QString dest = destUrl.toLocalFile();
    const QByteArray _src(QFile::encodeName(src));
    const QByteArray _dest(QFile::encodeName(dest));
    // The errno of renameat2(), 0 when it was not called.
    int rename_errno = 0;
#if HAVE_RENAMEAT2
    // RENAME_NOREPLACE makes the kernel refuse a destination that exists when the rename happens,
    // including one created after the checks below. Any failure goes through those checks, which
    // pick the error to report. EINVAL and ENOSYS come from a filesystem or a kernel without the flag.
    if (!(_flags & KIO::Overwrite)) {
        if (::renameat2(AT_FDCWD, _src.constData(), AT_FDCWD, _dest.constData(), RENAME_NOREPLACE) == 0) {
            return WorkerResult::pass();
        }
        rename_errno = errno;
    }
#endif

    QT_STATBUF buff_src;
    if (QT_LSTAT(_src.data(), &buff_src) == -1) {
        if (errno == EACCES) {
            return WorkerResult::fail(KIO::ERR_ACCESS_DENIED, src);
        } else {
            return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, src);
        }
    }

    QT_STATBUF buff_dest;
    // stat symlinks here (lstat, not stat), to avoid ERR_IDENTICAL_FILES when replacing symlink
    // with its target (#169547)
    bool dest_exists = (QT_LSTAT(_dest.data(), &buff_dest) != -1);
    if (dest_exists) {
        // Try QFile::rename(), this can help when renaming 'a' to 'A' on a case-insensitive
        // filesystem, e.g. FAT32/VFAT.
        if (src != dest && QString::compare(src, dest, Qt::CaseInsensitive) == 0) {
            qCDebug(KIO_FILE) << "Dest already exists; detected special case of lower/uppercase renaming"
                              << "in same dir on a case-insensitive filesystem, try with QFile::rename()"
                              << "(which uses 2 rename calls)";
            if (QFile::rename(src, dest)) {
                return WorkerResult::pass();
            }
        }

        if (same_inode(buff_dest, buff_src)) {
            return WorkerResult::fail(KIO::ERR_IDENTICAL_FILES, dest);
        }

        if (S_ISDIR(buff_dest.st_mode)) {
            return WorkerResult::fail(KIO::ERR_DIR_ALREADY_EXIST, dest);
        }

        if (!(_flags & KIO::Overwrite)) {
            return WorkerResult::fail(KIO::ERR_FILE_ALREADY_EXIST, dest);
        }
    } else if (rename_errno == EEXIST) {
        // The destination the kernel refused has been removed since then. The rename still fails.
        return WorkerResult::fail(KIO::ERR_FILE_ALREADY_EXIST, dest);
    }

    // A failed renameat2() already holds the answer of a rename, unless the flag is unsupported.
    if (rename_errno == 0 || rename_errno == EINVAL || rename_errno == ENOSYS) {
        if (::rename(_src.data(), _dest.data()) == 0) {
            return WorkerResult::pass();
        }
        rename_errno = errno;
    }

    if ((rename_errno == EACCES) || (rename_errno == EPERM)) {
        return WorkerResult::fail(KIO::ERR_WRITE_ACCESS_DENIED, dest);
    } else if (rename_errno == EXDEV) {
        return WorkerResult::fail(KIO::ERR_UNSUPPORTED_ACTION, QStringLiteral("rename"));
    } else if (rename_errno == EROFS) { // The file is on a read-only filesystem
        return WorkerResult::fail(KIO::ERR_CANNOT_DELETE, src);
    } else if (rename_errno == ENOENT) {
        // src was removed, TOCTOU case
        return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, src);
    }
    qCWarning(KIO_FILE) << "Could not rename file" << _src << "to" << _dest << ":" << strerror(rename_errno) << "(" << rename_errno << ")";
    return WorkerResult::fail(KIO::ERR_CANNOT_RENAME, src);
}

WorkerResult FileProtocol::symlink(const QString &target, const QUrl &_destUrl, KIO::JobFlags flags)
{
    // Assume dest is local too (wouldn't be here otherwise)
    const QUrl destUrl = localFileWithoutHostname(_destUrl);
    const QString dest = destUrl.toLocalFile();
    const QByteArray dest_c = QFile::encodeName(dest);

    if (::symlink(QFile::encodeName(target).constData(), dest_c.constData()) == 0) {
        return WorkerResult::pass();
    }

    // Does the destination already exist ?
    if (errno == EEXIST) {
        if (flags & KIO::Overwrite) {
            // The new link is created under a free name in the same folder, then renamed over the
            // destination, which replaces it in one step. The name is short, so it fits whatever the
            // length of the destination name.
            const QByteArray target_c = QFile::encodeName(target);
            const QByteArray folder = dest_c.left(dest_c.lastIndexOf('/') + 1);
            QByteArray temporary;
            int created = -1;
            for (int attempt = 0; attempt < 100 && created != 0; ++attempt) {
                temporary = folder + ".kio-symlink-" + QByteArray::number(QRandomGenerator::global()->generate(), 36);
                created = ::symlink(target_c.constData(), temporary.constData());
                if (created != 0 && errno != EEXIST) {
                    break;
                }
            }
            if (created != 0) {
                // A folder that cannot be written to refuses the removal of the destination as well.
                const bool folderRefused = (errno == EACCES || errno == EPERM || errno == EROFS);
                return WorkerResult::fail(folderRefused ? KIO::ERR_CANNOT_DELETE : KIO::ERR_CANNOT_SYMLINK, dest);
            }
            if (::rename(temporary.constData(), dest_c.constData()) != 0) {
                ::unlink(temporary.constData());
                return WorkerResult::fail(KIO::ERR_CANNOT_DELETE, dest);
            }
            return WorkerResult::pass();
        } else {
            if (QT_STATBUF buff_dest; QT_LSTAT(dest_c.constData(), &buff_dest) == 0) {
                return WorkerResult::fail(S_ISDIR(buff_dest.st_mode) ? KIO::ERR_DIR_ALREADY_EXIST : KIO::ERR_FILE_ALREADY_EXIST, dest);
            } else { // Can't happen, we already know "dest" exists
                return WorkerResult::fail(KIO::ERR_CANNOT_SYMLINK, dest);
            }

            return WorkerResult::pass();
        }
    }

    // Permission error, could be that the filesystem doesn't support symlinks
    if (errno == EPERM) {
        // "dest" doesn't exist, get the filesystem type of the parent dir
        const QString parentDir = destUrl.adjusted(QUrl::StripTrailingSlash | QUrl::RemoveFilename).toLocalFile();
        const KFileSystemType::Type fsType = KFileSystemType::fileSystemType(parentDir);

        if (fsType == KFileSystemType::Fat || fsType == KFileSystemType::Exfat) {
            const QString msg = i18nc(
                "The first arg is the path to the symlink that couldn't be created, the second"
                "arg is the filesystem type (e.g. vfat, exfat)",
                "Could not create symlink \"%1\".\n"
                "The destination filesystem (%2) doesn't support symlinks.",
                dest,
                KFileSystemType::fileSystemName(fsType));

            return WorkerResult::fail(KIO::ERR_WORKER_DEFINED, msg);
        }
    }

    return WorkerResult::fail(KIO::ERR_CANNOT_SYMLINK, dest);
}

WorkerResult FileProtocol::deleteUnder(int dfd, KIO::filesize_t &removed)
{
    // fdopendir takes the descriptor over, so closedir is what closes it.
    DIR *dir = fdopendir(dfd);
    if (!dir) {
        ::close(dfd);
        return WorkerResult::fail(KIO::ERR_CANNOT_ENTER_DIRECTORY, QString());
    }
    const auto closeDir = qScopeGuard([dir] {
        closedir(dir);
    });

    // Read the directory before removing anything from it. Some filesystems, such as some NFS mounts,
    // skip entries of a directory that changes while it is read, and an entry skipped here would be
    // left behind. Like rm -r, at most maxEntries are held at a time, so that a huge directory does
    // not take up a lot of memory.
    constexpr qsizetype maxEntries = 100000;
    struct Entry {
        QByteArray name;
        unsigned char type = DT_UNKNOWN;
    };
    QList<Entry> entries;
    while (true) {
        entries.clear();
        while (entries.size() < maxEntries) {
            struct dirent *entry = readdir(dir);
            if (!entry) {
                break;
            }
            const QByteArrayView name(entry->d_name);
            if (name != "." && name != "..") {
                entries.append({QByteArray(entry->d_name), entry->d_type});
            }
        }

        for (const Entry &entry : std::as_const(entries)) {
            if (wasKilled()) {
                return WorkerResult::pass();
            }

            // Reading the directory says what kind of entry it is, so only the size is asked for, and it is
            // asked of the name in this very directory rather than of a path resolved from the root again.
            unsigned char type = entry.type;
            KIO::filesize_t size = 0;
            if (type != DT_DIR) {
                QT_STATBUF buf;
                if (FSTATAT(dirfd(dir), entry.name.constData(), &buf, AT_SYMLINK_NOFOLLOW) == 0) {
                    if (type == DT_UNKNOWN) {
                        type = S_ISDIR(buf.st_mode) ? DT_DIR : (S_ISLNK(buf.st_mode) ? DT_LNK : DT_REG);
                    }
                    if (type != DT_LNK && type != DT_DIR) {
                        size = KIO::filesize_t(buf.st_size);
                    }
                }
            }

            if (type == DT_DIR) {
                const int sub = ::openat(dirfd(dir), entry.name.constData(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (sub < 0) {
                    // An entry removed by someone else since the directory was read is already gone, which
                    // is all that was asked of it.
                    if (errno == ENOENT) {
                        continue;
                    }
                    return WorkerResult::fail(KIO::ERR_CANNOT_ENTER_DIRECTORY, QFile::decodeName(entry.name));
                }
                auto result = deleteUnder(sub, removed);
                if (!result.success()) {
                    return result;
                }
                if (wasKilled()) {
                    return WorkerResult::pass();
                }
                if (::unlinkat(dirfd(dir), entry.name.constData(), AT_REMOVEDIR) != 0 && errno != ENOENT) {
                    return WorkerResult::fail(KIO::ERR_CANNOT_DELETE, QFile::decodeName(entry.name));
                }
                continue;
            }

            if (::unlinkat(dirfd(dir), entry.name.constData(), 0) != 0) {
                if (errno == ENOENT) {
                    continue;
                }
                return WorkerResult::fail(KIO::ERR_CANNOT_DELETE, QFile::decodeName(entry.name));
            }
            if (size > 0) {
                // SlaveBase says this at most ten times a second, holding back the rest.
                removed += size;
                processedSize(removed);
            }
        }

        if (entries.size() < maxEntries) {
            return WorkerResult::pass();
        }
        // Reading stopped at maxEntries, so entries may be left. Reading on from here can skip some of
        // them for the same reason, so the directory is read again from the start, which rewinddir()
        // makes show the directory as it is now.
        rewinddir(dir);
    }
}

WorkerResult FileProtocol::deleteRecursive(const QString &path)
{
    const int dfd = ::open(QFile::encodeName(path).constData(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) {
        return WorkerResult::fail(KIO::ERR_CANNOT_ENTER_DIRECTORY, path);
    }
    KIO::filesize_t removed = 0;
    return deleteUnder(dfd, removed);
}

WorkerResult FileProtocol::del(const QUrl &_url, bool isfile)
{
    const QUrl url = localFileWithoutHostname(_url);
    const QString path = url.toLocalFile();
    const QByteArray _path(QFile::encodeName(path));
    /*!***
     * Delete files
     *****/

    if (isfile) {
        // qDebug() << "Deleting file "<< url;

        if (::unlink(_path.data()) == -1) {
            if ((errno == EACCES) || (errno == EPERM)) {
                return WorkerResult::fail(KIO::ERR_ACCESS_DENIED, path);
            } else if (errno == EISDIR) {
                return WorkerResult::fail(KIO::ERR_IS_DIRECTORY, path);
            } else {
                return WorkerResult::fail(KIO::ERR_CANNOT_DELETE, path);
            }
        }
    } else {
        /*!***
         * Delete empty directory
         *****/

        // qDebug() << "Deleting directory " << url;
        if (metaData(QStringLiteral("recurse")) == QLatin1String("true")) {
            auto result = deleteRecursive(path);
            if (!result.success()) {
                return result;
            }
        }
        if (wasKilled()) {
            return WorkerResult::pass();
        }
        if (QT_RMDIR(_path.data()) == -1) {
            if ((errno == EACCES) || (errno == EPERM)) {
                return WorkerResult::fail(KIO::ERR_ACCESS_DENIED, path);
            } else {
                // qDebug() << "could not rmdir " << perror;
                return WorkerResult::fail(KIO::ERR_CANNOT_RMDIR, path);
            }
        }
    }
    return WorkerResult::pass();
}

WorkerResult FileProtocol::chown(const QUrl &_url, const QString &owner, const QString &group)
{
    const QUrl url = localFileWithoutHostname(_url);
    const QString path = url.toLocalFile();
    const QByteArray _path(QFile::encodeName(path));
    uid_t uid;
    gid_t gid;

    // get uid from given owner
    {
        struct passwd *p = ::getpwnam(owner.toLocal8Bit().constData());

        if (!p) {
            return WorkerResult::fail(KIO::ERR_WORKER_DEFINED, i18n("Could not get user id for given user name %1", owner));
        }

        uid = p->pw_uid;
    }

    // get gid from given group
    {
        struct group *p = ::getgrnam(group.toLocal8Bit().constData());

        if (!p) {
            return WorkerResult::fail(KIO::ERR_WORKER_DEFINED, i18n("Could not get group id for given group name %1", group));
        }

        gid = p->gr_gid;
    }

    if (::chown(_path.constData(), uid, gid) == -1) {
        switch (errno) {
        case EPERM:
        case EACCES:
            return WorkerResult::fail(KIO::ERR_ACCESS_DENIED, path);
            break;
        case ENOSPC:
            return WorkerResult::fail(KIO::ERR_DISK_FULL, path);
            break;
        default:
            return WorkerResult::fail(KIO::ERR_CANNOT_CHOWN, path);
        }
    }

    return WorkerResult::pass();
}

WorkerResult FileProtocol::stat(const QUrl &url)
{
    if (!isLocalFileSameHost(url)) {
        return redirect(url);
    }

    if (!url.host().isEmpty()) {
        // Canonicalize file://localhost/path (or file://<thishost>/path) to
        // file:///path via a redirection, so callers don't keep the host and
        // mis-resolve it as a bogus UNC path //host/path. See BUG 483297.
        redirection(url.adjusted(QUrl::RemoveAuthority));
        return WorkerResult::pass();
    }

    /* directories may not have a slash at the end if
     * we want to stat() them; it requires that we
     * change into it .. which may not be allowed
     * stat("/is/unaccessible")  -> rwx------
     * stat("/is/unaccessible/") -> EPERM            H.Z.
     * This is the reason for the -1
     */
    const QString path(url.adjusted(QUrl::StripTrailingSlash).toLocalFile());
    const QByteArray _path(QFile::encodeName(path));

    const KIO::StatDetails details = getStatDetails();

    UDSEntry entry;
    if (!createUDSEntry(url.fileName(), AT_FDCWD, _path.constData(), _path, entry, details, path)) {
        return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, path);
    }
    statEntry(entry);

    return WorkerResult::pass();
}

int FileProtocol::setACL(const char *path, mode_t perm, bool directoryDefault)
{
    int ret = 0;
#if HAVE_POSIX_ACL

    const QString ACLString = metaData(QStringLiteral("ACL_STRING"));
    const QString defaultACLString = metaData(QStringLiteral("DEFAULT_ACL_STRING"));
    // Empty strings mean leave as is
    if (!ACLString.isEmpty()) {
        acl_t acl = nullptr;
        if (ACLString == QLatin1String("ACL_DELETE")) {
            // user told us to delete the extended ACL, so let's write only
            // the minimal (UNIX permission bits) part
            acl = ACLPortability::acl_from_mode(perm);
        }
        acl = acl_from_text(ACLString.toLatin1().constData());
        if (acl_valid(acl) == 0) { // let's be safe
            ret = acl_set_file(path, ACL_TYPE_ACCESS, acl);
            // qDebug() << "Set ACL on:" << path << "to:" << aclToText(acl);
        }
        acl_free(acl);
        if (ret != 0) {
            return ret; // better stop trying right away
        }
    }

    if (directoryDefault && !defaultACLString.isEmpty()) {
        if (defaultACLString == QLatin1String("ACL_DELETE")) {
            // user told us to delete the default ACL, do so
            ret += acl_delete_def_file(path);
        } else {
            acl_t acl = acl_from_text(defaultACLString.toLatin1().constData());
            if (acl_valid(acl) == 0) { // let's be safe
                ret += acl_set_file(path, ACL_TYPE_DEFAULT, acl);
                // qDebug() << "Set Default ACL on:" << path << "to:" << aclToText(acl);
            }
            acl_free(acl);
        }
    }
#else
    Q_UNUSED(path);
    Q_UNUSED(perm);
    Q_UNUSED(directoryDefault);
#endif
    return ret;
}
