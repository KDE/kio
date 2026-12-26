/*
    This file is part of the KDE libraries
    SPDX-FileCopyrightText: 2003 Waldo Bastian <bastian@kde.org>
    SPDX-FileCopyrightText: 2007 David Faure <faure@kde.org>

    SPDX-License-Identifier: LGPL-2.0-only
*/

#include "kmountpoint.h"
#include "kmountpoint_p.h"

#include <stdlib.h>

#include "../utils_p.h"
#include "kioglobal_p.h" // Defines QT_LSTAT on windows to kio_windows_lstat
#include <config-kmountpoint.h>

#include <QAtomicInt>
#include <QCache>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGlobalStatic>
#include <QMutex>
#include <QTextStream>

#include <qplatformdefs.h>

#include <algorithm>

#ifdef Q_OS_LINUX
#include <sys/sysmacros.h> // major(), minor()
#endif

using namespace Qt::StringLiterals;

#ifdef Q_OS_WIN
#include <qt_windows.h>
static const Qt::CaseSensitivity cs = Qt::CaseInsensitive;
#else
static const Qt::CaseSensitivity cs = Qt::CaseSensitive;
#endif

// This is the *BSD branch
#if HAVE_SYS_MOUNT_H
#if HAVE_SYS_PARAM_H
#include <sys/param.h>
#endif
// FreeBSD has a table of names of mount-options in mount.h, which is only
// defined (as MNTOPT_NAMES) if _WANT_MNTOPTNAMES is defined.
#define _WANT_MNTOPTNAMES
#include <sys/mount.h>
#undef _WANT_MNTOPTNAMES
#endif

#if HAVE_FSTAB_H
#include <fstab.h>
#endif

// Linux
#if HAVE_LIB_MOUNT
#include <libmount/libmount.h>
#include <sys/sysmacros.h>
#if HAVE_STATX_MNT_ID_UNIQUE
#include <fcntl.h>
#include <sys/stat.h>
#endif
#if HAVE_STATMOUNT
#include <linux/magic.h>
#include <linux/mount.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#endif

static bool isNetfs(const QString &mountType)
{
    // List copied from util-linux/libmount/src/utils.c mnt_fstype_is_netfs
    static const std::vector<QLatin1StringView> netfsList{
        "cifs"_L1,
        "smb3"_L1,
        "smbfs"_L1,
        "nfs"_L1,
        "nfs3"_L1,
        "nfs4"_L1,
        "afs"_L1,
        "ncpfs"_L1,
        "glusterfs"_L1,
        "ceph"_L1,
        "fuse.curlftpfs"_L1,
        "fuse.sshfs"_L1,
        "fuse.ceph"_L1,
        "9p"_L1,
    };

    return std::ranges::any_of(netfsList, [mountType](QLatin1StringView netfs) {
        return mountType == netfs;
    });
}

static bool isPseudoFs(const QString &mountType)
{
    // List copied from util-linux/libmount/src/utils.c mnt_fstype_is_pseudofs
    static const std::vector<QLatin1StringView> pseudofsList{
        "anon_inodefs"_L1,
        "apparmorfs"_L1,
        "autofs"_L1,
        "bdev"_L1,
        "binder"_L1,
        "binfmt_misc"_L1,
        "bpf"_L1,
        "cgroup"_L1,
        "cgroup2"_L1,
        "configfs"_L1,
        "cpuset"_L1,
        "debugfs"_L1,
        "devfs"_L1,
        "devpts"_L1,
        "devtmpfs"_L1,
        "dlmfs"_L1,
        "dmabuf"_L1,
        "drm"_L1,
        "efivarfs"_L1,
        "fuse"_L1,
        "fuse.archivemount"_L1,
        "fuse.avfsd"_L1,
        "fuse.dumpfs"_L1,
        "fuse.encfs"_L1,
        "fuse.gvfs-fuse-daemon"_L1,
        "fuse.gvfsd-fuse"_L1,
        "fuse.kio-fuse"_L1,
        "fuse.lxcfs"_L1,
        "fuse.portal"_L1,
        "fuse.rofiles-fuse"_L1,
        "fuse.vmware-vmblock"_L1,
        "fuse.xwmfs"_L1,
        "fusectl"_L1,
        "hugetlbfs"_L1,
        "ipathfs"_L1,
        "mqueue"_L1,
        "nfsd"_L1,
        "none"_L1,
        "nsfs"_L1,
        "overlay"_L1,
        "pidfs"_L1,
        "pipefs"_L1,
        "proc"_L1,
        "pstore"_L1,
        "ramfs"_L1,
        "resctrl"_L1,
        "rootfs"_L1,
        "rpc_pipefs"_L1,
        "securityfs"_L1,
        "selinuxfs"_L1,
        "smackfs"_L1,
        "sockfs"_L1,
        "spufs"_L1,
        "sysfs"_L1,
        "tmpfs"_L1,
        "tracefs"_L1,
        "usbfs"_L1,
        "vboxsf"_L1,
        "virtiofs"_L1,
    };

    return std::ranges::any_of(pseudofsList, [mountType](QLatin1StringView pseudofs) {
        return mountType == pseudofs;
    });
}

class KMountPointPrivate
{
public:
    static KMountPoint::List currentMountPoints(KMountPoint::DetailsNeededFlags infoNeeded, bool resolvePaths);
    void resolveGvfsMountPoints(KMountPoint::List &result);
    void finalizePossibleMountPoint(KMountPoint::DetailsNeededFlags infoNeeded);
    void setAdditionalDetails(KMountPoint::DetailsNeededFlags infoNeeded);
#if HAVE_LIB_MOUNT && HAVE_STATX_MNT_ID_UNIQUE && HAVE_STATMOUNT
    static KMountPoint::Ptr statMount(quint64 uniqueMountId, bool *supported);
#endif

    QString m_mountedFrom;
    QString m_device; // Only available when the NeedRealDeviceName flag was set.
    QString m_mountPoint;
    QString m_mountType;
    QStringList m_mountOptions;
    dev_t m_deviceId = 0;
    // The unique mount id (STATX_MNT_ID_UNIQUE) when the kernel provides it, 0 otherwise.
    quint64 m_mountId = 0;
    bool m_isNetFs = false;
    bool m_isPseudoFs = false;
};

KMountPoint::KMountPoint()
    : d(new KMountPointPrivate)
{
}

KMountPoint::~KMountPoint() = default;

#if HAVE_GETMNTINFO

#ifdef MNTOPT_NAMES
static struct mntoptnames bsdOptionNames[] = {MNTOPT_NAMES};

/* Get mount options from flags and puts human-readable version in list
 *
 * Appends all positive options found in flags to the list
 * This is roughly paraphrased from FreeBSD's mount.c, prmount().
 */
static void translateMountOptions(QStringList &list, uint64_t flags)
{
    const struct mntoptnames *optionInfo = bsdOptionNames;

    // Not all 64 bits are useful option names
    flags = flags & MNT_VISFLAGMASK;
    // Chew up options as long as we're in the table and there
    // are any flags left.
    for (; flags != 0 && optionInfo->o_opt != 0; ++optionInfo) {
        if (flags & optionInfo->o_opt) {
            list.append(QString::fromLatin1(optionInfo->o_name));
            flags &= ~optionInfo->o_opt;
        }
    }
}
#else
/* Get mount options from flags and puts human-readable version in list
 *
 * This default version just puts the hex representation of flags
 * in the list, because there is no human-readable version.
 */
static void translateMountOptions(QStringList &list, uint64_t flags)
{
    list.append(QStringLiteral("0x%1").arg(QString::number(flags, 16)));
}
#endif

#endif // HAVE_GETMNTINFO

void KMountPointPrivate::finalizePossibleMountPoint(KMountPoint::DetailsNeededFlags infoNeeded)
{
    QString potentialDevice;
    if (const auto tag = "UUID="_L1; m_mountedFrom.startsWith(tag)) {
        potentialDevice = QFile::symLinkTarget("/dev/disk/by-uuid/"_L1 + QStringView(m_mountedFrom).mid(tag.size()));
    } else if (const auto tag = "LABEL="_L1; m_mountedFrom.startsWith(tag)) {
        potentialDevice = QFile::symLinkTarget("/dev/disk/by-label/"_L1 + QStringView(m_mountedFrom).mid(tag.size()));
    }

    if (QFile::exists(potentialDevice)) {
        m_mountedFrom = potentialDevice;
    }

    setAdditionalDetails(infoNeeded);

    // Chop trailing slash
    Utils::removeTrailingSlash(m_mountedFrom);
}

void KMountPointPrivate::setAdditionalDetails(KMountPoint::DetailsNeededFlags infoNeeded)
{
    if (infoNeeded & KMountPoint::NeedRealDeviceName) {
        if (m_mountedFrom.startsWith(QLatin1Char('/'))) {
            m_device = QFileInfo(m_mountedFrom).canonicalFilePath();
        }
    }
}

KMountPoint::List KMountPoint::possibleMountPoints(DetailsNeededFlags infoNeeded)
{
    KMountPoint::List result;

#ifdef Q_OS_WIN
    result = KMountPoint::currentMountPoints(infoNeeded);

#elif HAVE_LIB_MOUNT
    if (struct libmnt_table *table = mnt_new_table()) {
        // By default parses "/etc/fstab"
        if (mnt_table_parse_fstab(table, nullptr) == 0) {
            struct libmnt_iter *itr = mnt_new_iter(MNT_ITER_FORWARD);
            struct libmnt_fs *fs;

            while (mnt_table_next_fs(table, itr, &fs) == 0) {
                const char *fsType = mnt_fs_get_fstype(fs);
                if (qstrcmp(fsType, "swap") == 0) {
                    continue;
                }

                Ptr mp(new KMountPoint);
                mp->d->m_mountType = QFile::decodeName(fsType);
                mp->d->m_isNetFs = isNetfs(mp->d->m_mountType);
                mp->d->m_isPseudoFs = ::isPseudoFs(mp->d->m_mountType);
                const char *target = mnt_fs_get_target(fs);
                mp->d->m_mountPoint = QFile::decodeName(target);

                if (QT_STATBUF buff; QT_LSTAT(target, &buff) == 0) {
                    mp->d->m_deviceId = buff.st_dev;
                }

                // First field in /etc/fstab, e.g. /dev/sdXY, LABEL=, UUID=, /some/bind/mount/dir
                // or some network mount
                if (const char *source = mnt_fs_get_source(fs)) {
                    mp->d->m_mountedFrom = QFile::decodeName(source);
                }

                if (infoNeeded & NeedMountOptions) {
                    mp->d->m_mountOptions = QFile::decodeName(mnt_fs_get_options(fs)).split(QLatin1Char(','));
                }

                mp->d->finalizePossibleMountPoint(infoNeeded);
                result.append(mp);
            }
            mnt_free_iter(itr);
        }

        mnt_free_table(table);
    }
#elif HAVE_FSTAB_H

    QFile f{QLatin1StringView(FSTAB)};
    if (!f.open(QIODevice::ReadOnly)) {
        return result;
    }

    QTextStream t(&f);
    QString s;

    while (!t.atEnd()) {
        s = t.readLine().simplified();
        if (s.isEmpty() || (s[0] == QLatin1Char('#'))) {
            continue;
        }

        // not empty or commented out by '#'
        const QStringList item = s.split(QLatin1Char(' '));

        if (item.count() < 4) {
            continue;
        }

        Ptr mp(new KMountPoint);

        int i = 0;
        mp->d->m_mountedFrom = item[i++];
        mp->d->m_mountPoint = item[i++];
        mp->d->m_mountType = item[i++];
        if (mp->d->m_mountType == "swap"_L1) {
            continue;
        }
        mp->d->m_isNetFs = isNetfs(mp->d->m_mountType);
        mp->d->m_isPseudoFs = ::isPseudoFs(mp->d->m_mountType);
        QString options = item[i++];

        if (infoNeeded & NeedMountOptions) {
            mp->d->m_mountOptions = options.split(QLatin1Char(','));
        }

        mp->d->finalizePossibleMountPoint(infoNeeded);

        result.append(mp);
    } // while

    f.close();
#endif

    return result;
}

void KMountPointPrivate::resolveGvfsMountPoints(KMountPoint::List &result)
{
    if (m_mountedFrom == "gvfsd-fuse"_L1) {
        const QDir gvfsDir(m_mountPoint);
        const QStringList mountDirs = gvfsDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QString &mountDir : mountDirs) {
            const QString type = mountDir.section(QLatin1Char(':'), 0, 0);
            if (type.isEmpty()) {
                continue;
            }

            KMountPoint::Ptr gvfsmp(new KMountPoint);
            gvfsmp->d->m_mountedFrom = m_mountedFrom;
            gvfsmp->d->m_mountPoint = m_mountPoint + QLatin1Char('/') + mountDir;
            gvfsmp->d->m_mountType = type;
            gvfsmp->d->m_isNetFs = true;
            gvfsmp->d->m_isPseudoFs = true;
            result.append(gvfsmp);
        }
    }
}

KMountPoint::List KMountPointPrivate::currentMountPoints(KMountPoint::DetailsNeededFlags infoNeeded, bool resolvePaths)
{
    KMountPoint::List result;

#if HAVE_GETMNTINFO

#if GETMNTINFO_USES_STATVFS
    struct statvfs *mounted;
#else
    struct statfs *mounted;
#endif

    int num_fs = getmntinfo(&mounted, MNT_NOWAIT);

    result.reserve(num_fs);

    for (int i = 0; i < num_fs; i++) {
        KMountPoint::Ptr mp(new KMountPoint);
        mp->d->m_mountedFrom = QFile::decodeName(mounted[i].f_mntfromname);
        mp->d->m_mountPoint = QFile::decodeName(mounted[i].f_mntonname);
        mp->d->m_mountType = QFile::decodeName(mounted[i].f_fstypename);
        mp->d->m_isNetFs = isNetfs(mp->d->m_mountType);
        mp->d->m_isPseudoFs = ::isPseudoFs(mp->d->m_mountType);

        if (QT_STATBUF buff; resolvePaths && QT_LSTAT(mounted[i].f_mntonname, &buff) == 0) {
            mp->d->m_deviceId = buff.st_dev;
        }

        if (infoNeeded & KMountPoint::NeedMountOptions) {
            struct fstab *ft = getfsfile(mounted[i].f_mntonname);
            if (ft != nullptr) {
                QString options = QFile::decodeName(ft->fs_mntops);
                mp->d->m_mountOptions = options.split(QLatin1Char(','));
            } else {
                translateMountOptions(mp->d->m_mountOptions, mounted[i].f_flags);
            }
        }

        mp->d->setAdditionalDetails(infoNeeded);
        // TODO: Strip trailing '/' ?
        result.append(mp);
    }

#elif defined(Q_OS_WIN)
    // nothing fancy with infoNeeded but it gets the job done
    DWORD bits = GetLogicalDrives();
    if (!bits) {
        return result;
    }

    for (int i = 0; i < 26; i++) {
        if (bits & (1 << i)) {
            KMountPoint::Ptr mp(new KMountPoint);
            mp->d->m_mountPoint = QString(QLatin1Char('A' + i) + ":/"_L1);
            result.append(mp);
        }
    }

#elif HAVE_LIB_MOUNT
    if (struct libmnt_table *table = mnt_new_table()) {
        // if "/etc/mtab" is a regular file,
        // "/etc/mtab" is used by default instead of "/proc/self/mountinfo" file.
        // This leads to NTFS mountpoints being hidden.
        if (
#if QT_VERSION_CHECK(LIBMOUNT_MAJOR_VERSION, LIBMOUNT_MINOR_VERSION, LIBMOUNT_PATCH_VERSION) >= QT_VERSION_CHECK(2, 39, 0)
            mnt_table_parse_mtab(table, nullptr)
#else // backwards compat, the documentation advises to use nullptr so lets do that whenever possible
            mnt_table_parse_mtab(table, "/proc/self/mountinfo")
#endif
            == 0) {
            struct libmnt_iter *itr = mnt_new_iter(MNT_ITER_BACKWARD);
            struct libmnt_fs *fs;

            while (mnt_table_next_fs(table, itr, &fs) == 0) {
                KMountPoint::Ptr mp(new KMountPoint);
                const char *target = mnt_fs_get_target(fs);
                mp->d->m_mountPoint = QFile::decodeName(target);
                mp->d->m_mountedFrom = QFile::decodeName(mnt_fs_get_source(fs));
                mp->d->m_mountType = QFile::decodeName(mnt_fs_get_fstype(fs));
                mp->d->m_isNetFs = mnt_fs_is_netfs(fs) == 1;
                mp->d->m_isPseudoFs = mnt_fs_is_pseudofs(fs) == 1 || mp->d->m_mountType == "fuse.kio-fuse"_L1;

                uint mask_mnt_id = 0;
#if HAVE_STATX_MNT_ID_UNIQUE
                // Only the unique mount id, which is never reused while the system is up and
                // is therefore safe to cache. A non-zero m_mountId always means a unique id;
                // on a kernel too old to provide it statx clears the bit and m_mountId stays 0.
                mask_mnt_id = STATX_MNT_ID_UNIQUE;
#endif

                if (struct statx buff;
                    resolvePaths && statx(AT_FDCWD, target, AT_STATX_DONT_SYNC | AT_NO_AUTOMOUNT, STATX_INO | mask_mnt_id, &buff) == 0) {
                    mp->d->m_deviceId = makedev(buff.stx_dev_major, buff.stx_dev_minor);
#if HAVE_STATX_MNT_ID_UNIQUE
                    if (buff.stx_mask & mask_mnt_id) {
                        mp->d->m_mountId = (quint64)buff.stx_mnt_id;
                    }
#endif
                }

                if (infoNeeded & KMountPoint::NeedMountOptions) {
                    mp->d->m_mountOptions = QFile::decodeName(mnt_fs_get_options(fs)).split(QLatin1Char(','));
                }

                if (resolvePaths) {
                    mp->d->resolveGvfsMountPoints(result);
                }
                mp->d->setAdditionalDetails(infoNeeded);
                result.push_back(mp);
            }

            mnt_free_iter(itr);
        }

        mnt_free_table(table);
    }
#endif

    return result;
}

KMountPoint::List KMountPoint::currentMountPoints(DetailsNeededFlags infoNeeded)
{
    return KMountPointPrivate::currentMountPoints(infoNeeded, true);
}

KMountPoint::List KIOPrivate::currentMountPointsWithoutPathResolution(KMountPoint::DetailsNeededFlags infoNeeded)
{
    return KMountPointPrivate::currentMountPoints(infoNeeded, false);
}

QString KMountPoint::mountedFrom() const
{
    return d->m_mountedFrom;
}

dev_t KMountPoint::deviceId() const
{
    return d->m_deviceId;
}

quint64 KMountPoint::mountId() const
{
    return d->m_mountId;
}

bool KMountPoint::isOnNetwork() const
{
    return d->m_isNetFs;
}

bool KMountPoint::isPseudoFs() const
{
    return d->m_isPseudoFs;
}

bool KMountPoint::isEncryptedFs() const
{
    return d->m_mountType == "fuse.gocryptfs"_L1 || d->m_mountType == "fuse.encfs"_L1 || d->m_mountType == "fuse.cryfs"_L1;
}

// The content of the sysfs attribute at @p path, empty when it is not there.
static QString readSysfsAttribute(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QString::fromLatin1(file.readAll().trimmed());
}

static bool isRemovableBlockDevice(const QString &sysRoot, const QString &deviceName, int depth)
{
    // A name with a slash, or a device stack deeper than any real one, is not followed.
    if (deviceName.isEmpty() || deviceName.contains(u'/') || depth > 8) {
        return false;
    }
    const QString classPath = sysRoot + "/class/block/"_L1 + deviceName;

    // A device-mapper (LUKS, LVM) or RAID device lists the devices under it in slaves.
    const QStringList slaves = QDir(classPath + "/slaves"_L1).entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot);
    if (!slaves.isEmpty()) {
        return std::any_of(slaves.cbegin(), slaves.cend(), [&sysRoot, depth](const QString &slave) {
            return isRemovableBlockDevice(sysRoot, slave, depth + 1);
        });
    }

    QString diskPath = QFileInfo(classPath).canonicalFilePath();
    if (diskPath.isEmpty()) {
        return false;
    }
    // The removable attribute is on the whole disk, which is the parent of a partition.
    if (QFileInfo::exists(diskPath + "/partition"_L1)) {
        diskPath = QFileInfo(diskPath).path();
    }
    if (readSysfsAttribute(diskPath + "/removable"_L1) == "1"_L1) {
        return true;
    }

    // Most USB disks report no removable media. The port they are plugged into, or the PCIe slot of a
    // Thunderbolt disk, says "removable" when it can be reached from outside the machine. An SD card
    // is an MMC device of type SD, an eMMC is of type MMC.
    const QString devicesRoot = QFileInfo(sysRoot + "/devices"_L1).canonicalFilePath() + u'/';
    for (QString path = QFileInfo(diskPath).path(); path.startsWith(devicesRoot); path = QFileInfo(path).path()) {
        if (readSysfsAttribute(path + "/removable"_L1) == "removable"_L1 || readSysfsAttribute(path + "/type"_L1) == "SD"_L1) {
            return true;
        }
    }
    return false;
}

bool KMountPointPrivateSysfs::isRemovableBlockDevice(const QString &sysRoot, const QString &deviceName)
{
    return ::isRemovableBlockDevice(sysRoot, deviceName, 0);
}

bool KIOPrivate::isOnRemovableDevice(const KMountPoint &mountPoint)
{
#ifdef Q_OS_LINUX
    const QString mountedFrom = mountPoint.mountedFrom();
    const dev_t deviceId = mountPoint.deviceId();
    QString deviceName;
    if (mountedFrom.startsWith("/dev/"_L1)) {
        // /dev/mapper/luks-... and /dev/disk/by-uuid/... are links to the device node.
        const QString node = QFileInfo(mountedFrom).canonicalFilePath();
        deviceName = QFileInfo(node.isEmpty() ? mountedFrom : node).fileName();
    } else if (deviceId != 0) {
        // A filesystem that names its source otherwise. A network filesystem has no block device there.
        const QString sysDevice = QStringLiteral("/sys/dev/block/%1:%2").arg(major(deviceId)).arg(minor(deviceId));
        deviceName = QFileInfo(QFileInfo(sysDevice).canonicalFilePath()).fileName();
    }
    return KMountPointPrivateSysfs::isRemovableBlockDevice(QStringLiteral("/sys"), deviceName);
#else
    Q_UNUSED(mountPoint)
    return false;
#endif
}

QString KMountPoint::realDeviceName() const
{
    return d->m_device;
}

QString KMountPoint::mountPoint() const
{
    return d->m_mountPoint;
}

QString KMountPoint::mountType() const
{
    return d->m_mountType;
}

QStringList KMountPoint::mountOptions() const
{
    return d->m_mountOptions;
}

KMountPoint::List::List()
    : QList<Ptr>()
{
}

KMountPoint::Ptr KMountPoint::List::findByPath(const QString &path) const
{
    KMountPoint::Ptr result;
#if HAVE_STATX_MNT_ID_UNIQUE
    const uint mask = STATX_MNT_ID_UNIQUE;
    // The mount id is VFS metadata: do not synchronize attributes with a remote server.
    // If we have statx, there is no need to guess. take the mount id from statx and get the mountpoint.
    if (struct statx buff; statx(AT_FDCWD, QFile::encodeName(path).constData(), AT_STATX_DONT_SYNC | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, mask, &buff) == 0
        && (buff.stx_mask & mask)) {
        auto it = std::find_if(this->cbegin(), this->cend(), [&buff](const KMountPoint::Ptr &mountPtr) {
            return mountPtr->d->m_mountId == buff.stx_mnt_id;
        });

        if (it != this->cend()) {
            return *it;
        }
    }
#endif

#ifdef Q_OS_WIN
    const QString realPath = QDir::fromNativeSeparators(QDir(path).absolutePath());
#else
    /* If the path contains symlinks, get the real name */
    QFileInfo fileinfo(path);
    // canonicalFilePath won't work unless file exists
    const QString realPath = fileinfo.exists() && !fileinfo.isSymLink() ? fileinfo.canonicalFilePath() : fileinfo.absolutePath();
#endif

    if (QT_STATBUF buff; QT_LSTAT(QFile::encodeName(realPath).constData(), &buff) == 0) {
        auto it = std::find_if(this->cbegin(), this->cend(), [&buff, &realPath](const KMountPoint::Ptr &mountPtr) {
            // For a bind mount, the deviceId() is that of the base mount point, e.g. /mnt/foo,
            // however the path we're looking for, e.g. /home/user/bar, doesn't start with the
            // mount point of the base device, so we go on searching
            return mountPtr->deviceId() == buff.st_dev && realPath.startsWith(mountPtr->mountPoint());
        });

        if (it != this->cend()) {
            result = *it;
        }
    }

    return result;
}

KMountPoint::Ptr KMountPoint::List::findByDevice(const QString &device) const
{
    const QString realDevice = QFileInfo(device).canonicalFilePath();
    if (realDevice.isEmpty()) { // d->m_device can be empty in the loop below, don't match empty with it
        return Ptr();
    }
    for (const KMountPoint::Ptr &mountPoint : *this) {
        if (realDevice.compare(mountPoint->d->m_device, cs) == 0 || realDevice.compare(mountPoint->d->m_mountedFrom, cs) == 0) {
            return mountPoint;
        }
    }
    return Ptr();
}

KMountPoint::Ptr KMountPoint::List::findByMountId(quint64 mountId) const
{
#if HAVE_STATX_MNT_ID_UNIQUE
    Q_ASSERT(mountId);
    for (const KMountPoint::Ptr &mountPoint : *this) {
        if (mountPoint->d->m_mountId == mountId) {
            return mountPoint;
        }
    }
#else
    Q_UNUSED(mountId)
#endif
    return Ptr();
}

#if HAVE_LIB_MOUNT && HAVE_STATX_MNT_ID_UNIQUE && HAVE_STATMOUNT
// statmount() reads the kernel mount tree. Unlike currentMountPoints(), which statx()es every mount point,
// it walks no path and calls into no filesystem, so a network server that does not answer cannot block it.
// *supported is false when this kernel cannot answer, and the caller has to re-read the mount table.
// libmount has mnt_fs_fetch_statmount() since 2.41, but before 2.43 it leaves the FUSE subtype out of the
// type, so an sshfs mount would read "fuse" and not count as a network filesystem.
KMountPoint::Ptr KMountPointPrivate::statMount(quint64 uniqueMountId, bool *supported)
{
    // Set once the kernel has shown that it cannot answer, which stays so while the process runs.
    static QAtomicInt kernelCannotAnswer;
    if (kernelCannotAnswer.loadAcquire()) {
        *supported = false;
        return {};
    }
    constexpr quint64 fields = STATMOUNT_SB_BASIC | STATMOUNT_MNT_POINT | STATMOUNT_FS_TYPE | STATMOUNT_FS_SUBTYPE | STATMOUNT_SB_SOURCE;
    struct mnt_id_req request = {};
    request.size = MNT_ID_REQ_SIZE_VER0;
    request.mnt_id = uniqueMountId;
    request.param = fields | STATMOUNT_SUPPORTED_MASK;
    QByteArray buffer(4096, Qt::Uninitialized);
    while (::syscall(SYS_statmount, &request, buffer.data(), buffer.size(), 0) < 0) {
        if (errno == EOVERFLOW) {
            buffer.resize(buffer.size() * 2);
        } else if (errno != EINTR) {
            // ENOENT: no current mount has this id. ENOSYS, EPERM from a seccomp filter and EINVAL from a
            // kernel that does not know a field of the request do not change while the process runs.
            if (errno == ENOSYS || errno == EPERM || errno == EINVAL) {
                kernelCannotAnswer.storeRelease(1);
            }
            *supported = errno == ENOENT;
            return {};
        }
    }
    // A field that is empty for this mount, such as the subtype of a non-FUSE mount, is left out of mask,
    // and a kernel ignores a field it does not know, so only supported_mask says which fields it can give.
    const auto *sm = reinterpret_cast<const struct statmount *>(buffer.constData());
    if (!(sm->mask & STATMOUNT_SUPPORTED_MASK) || (sm->supported_mask & fields) != fields) {
        kernelCannotAnswer.storeRelease(1);
        *supported = false;
        return {};
    }

    KMountPoint::Ptr mp(new KMountPoint);
    mp->d->m_mountId = uniqueMountId;
    mp->d->m_mountPoint = QFile::decodeName(sm->str + sm->mnt_point);
    mp->d->m_mountType = QFile::decodeName(sm->str + sm->fs_type);
    if (sm->mask & STATMOUNT_FS_SUBTYPE) {
        mp->d->m_mountType += QLatin1Char('.') + QFile::decodeName(sm->str + sm->fs_subtype);
    }
    if (sm->mask & STATMOUNT_SB_SOURCE) {
        mp->d->m_mountedFrom = QFile::decodeName(sm->str + sm->sb_source);
    }
    const QByteArray type = QFile::encodeName(mp->d->m_mountType);
    mp->d->m_isNetFs = mnt_fstype_is_netfs(type.constData()) == 1;
    mp->d->m_isPseudoFs = mnt_fstype_is_pseudofs(type.constData()) == 1 || mp->d->m_mountType == "fuse.kio-fuse"_L1;
    mp->d->m_deviceId = makedev(sm->sb_dev_major, sm->sb_dev_minor);
    // A btrfs subvolume reports its own device, not the one of the superblock. btrfs is local, so the
    // statx() that currentMountPoints() does cannot block on a server.
    if (sm->sb_magic == BTRFS_SUPER_MAGIC) {
        if (struct statx buff; statx(AT_FDCWD, sm->str + sm->mnt_point, AT_STATX_DONT_SYNC | AT_NO_AUTOMOUNT, STATX_INO, &buff) == 0) {
            mp->d->m_deviceId = makedev(buff.stx_dev_major, buff.stx_dev_minor);
        }
    }
    *supported = true;
    return mp;
}
#endif

#if HAVE_STATX_MNT_ID_UNIQUE
namespace
{
// Small process-wide cache of unique-mount-id -> mount point. A STATX_MNT_ID_UNIQUE
// id is never reused while the system is running and always denotes the same mount, so
// a cached entry never points at a different mount; a miss means a mount we have not seen
// yet, read with statmount(), or from a re-read of the table where statmount() is unavailable. QCache bounds the size and drops the least recently
// used entries. The cache only ever holds unique ids, so on a kernel without
// STATX_MNT_ID_UNIQUE it stays empty and every lookup falls through to a reparse.
//
// A mount can, however, keep its unique id while its mountPoint()/mountOptions() change
// under it ("mount --move", "mount -o remount"). To avoid serving a stale snapshot, a
// libmount monitor watches the kernel mount table and the entries still in the cache are
// refreshed whenever anything has changed since the last lookup.
struct MountIdCache {
    QMutex mutex;
    QCache<quint64, KMountPoint::Ptr> byUniqueId;
    // A copy touches its source and destination mount; browsing spans a few mounts.
    MountIdCache()
        : byUniqueId(16)
    {
    }

#if HAVE_LIB_MOUNT
    struct libmnt_monitor *monitor = nullptr;
    bool monitorSetUp = false;

    ~MountIdCache()
    {
        if (monitor) {
            mnt_unref_monitor(monitor);
        }
    }

    // Called with mutex held. When the mount table has changed since the last check,
    // refresh the entries we currently hold from a single re-read: a mount keeps its
    // unique id across "mount --move"/"mount -o remount", so its mountPoint()/
    // mountOptions() may have changed, and a mount that went away is dropped. Only
    // bothers when the cache actually stores entries.
    void refreshCacheIfMountsChanged()
    {
        if (byUniqueId.maxCost() <= 1) {
            return;
        }
        if (!monitorSetUp) {
            monitorSetUp = true;
            monitor = mnt_new_monitor();
            if (monitor && mnt_monitor_enable_kernel(monitor, 1) < 0) {
                mnt_unref_monitor(monitor);
                monitor = nullptr;
            }
        }
        if (!monitor) {
            return;
        }
        // Non-blocking poll: has anything changed since we last drained the monitor?
        if (mnt_monitor_wait(monitor, 0) <= 0) {
            return;
        }
        // Drain the queued events so the monitor is armed for the next change.
        const char *filename = nullptr;
        int eventType = 0;
        while (mnt_monitor_next_change(monitor, &filename, &eventType) == 0) { }
        // Re-read the table once and update only the ids we still hold.
        const QList<quint64> cachedIds = byUniqueId.keys();
        if (cachedIds.isEmpty()) {
            return;
        }
#if HAVE_STATMOUNT
        bool supported = true;
        for (const quint64 id : cachedIds) {
            const KMountPoint::Ptr fresh = KMountPointPrivate::statMount(id, &supported);
            if (!supported) {
                break;
            }
            if (fresh) {
                byUniqueId.insert(id, new KMountPoint::Ptr(fresh));
            } else {
                byUniqueId.remove(id);
            }
        }
        if (supported) {
            return;
        }
#endif
        const KMountPoint::List mounts = KMountPoint::currentMountPoints();
        for (const quint64 id : cachedIds) {
            if (const KMountPoint::Ptr fresh = mounts.findByMountId(id)) {
                byUniqueId.insert(id, new KMountPoint::Ptr(fresh));
            } else {
                byUniqueId.remove(id);
            }
        }
    }
#else
    void refreshCacheIfMountsChanged()
    {
    }
#endif
};
}
Q_GLOBAL_STATIC(MountIdCache, s_mountIdCache)
#endif

KMountPoint::Ptr KMountPoint::currentMountPointForUniqueId(quint64 uniqueMountId)
{
    if (uniqueMountId == 0) {
        return Ptr();
    }
#if HAVE_STATX_MNT_ID_UNIQUE
    MountIdCache *cache = s_mountIdCache();
    {
        QMutexLocker locker(&cache->mutex);
        cache->refreshCacheIfMountsChanged();
        if (Ptr *hit = cache->byUniqueId.object(uniqueMountId)) {
            return *hit;
        }
    }
    // Miss: ask the kernel for this one mount, or re-read the mount table (done outside the lock).
#if HAVE_LIB_MOUNT && HAVE_STATMOUNT
    bool supported = true;
    Ptr mp = KMountPointPrivate::statMount(uniqueMountId, &supported);
    if (!supported) {
        mp = currentMountPoints().findByMountId(uniqueMountId);
    }
#else
    const Ptr mp = currentMountPoints().findByMountId(uniqueMountId);
#endif
    if (mp) {
        // m_mountId only ever holds a unique id (see currentMountPoints()), so a match
        // here will keep denoting this same mount and is safe to cache.
        QMutexLocker locker(&cache->mutex);
        cache->byUniqueId.insert(uniqueMountId, new Ptr(mp));
    }
    return mp;
#else
    return currentMountPoints().findByMountId(uniqueMountId);
#endif
}

KMountPoint::Ptr KMountPoint::currentMountPointForPath(const QString &path)
{
#if HAVE_STATX_MNT_ID_UNIQUE
    // Resolve the path's unique mount id with a single statx and serve it from the id
    // cache, so repeated lookups under the same mount do not re-read the mount table.
    if (struct statx buff;
        statx(AT_FDCWD, QFile::encodeName(path).constData(), AT_STATX_DONT_SYNC | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, STATX_MNT_ID_UNIQUE, &buff) == 0
        && (buff.stx_mask & STATX_MNT_ID_UNIQUE)) {
        return currentMountPointForUniqueId(buff.stx_mnt_id);
    }
#endif
    return currentMountPoints().findByPath(path);
}

#if KIOCORE_BUILD_DEPRECATED_SINCE(6, 32)
bool KMountPoint::probablySlow() const
{
    return isOnRemoteStorage();
}
#endif

bool KMountPoint::isOnRemoteStorage() const
{
    /* clang-format off */
    return isOnNetwork()
        || d->m_mountType == "autofs"_L1
        || d->m_mountType == "subfs"_L1
        // Naive check, would be better for KmountPoint to distinguish fuse blk from fuse dev itself in the future
        || (d->m_mountType.startsWith("fuse."_L1) && !d->m_mountedFrom.startsWith("/dev/"_L1));
    /* clang-format on */
}

bool KMountPoint::testFileSystemFlag(FileSystemFlag flag) const
{
    /* clang-format off */
    const bool isMsDos = d->m_mountType == "msdos"_L1
                         || d->m_mountType == "fat"_L1
                         || d->m_mountType == "vfat"_L1;

    const bool isNtfs = d->m_mountType.contains("fuse.ntfs"_L1)
                        || d->m_mountType.contains("fuseblk.ntfs"_L1)
                        // fuseblk could really be anything. But its most common use is for NTFS mounts, these days.
                        || d->m_mountType == "fuseblk"_L1;

    const bool isSmb = d->m_mountType == "cifs"_L1
                       || d->m_mountType == "smb3"_L1
                       || d->m_mountType == "smbfs"_L1
                       // gvfs-fuse mounted SMB share
                       || d->m_mountType == "smb-share"_L1;

    // Copy-on-write filesystems. Whether one of these clones a particular file is still up to the
    // filesystem itself: XFS only does it when it was made with reflink support, and ZFS only from
    // the version that brought block cloning.
    const bool clonesFiles = d->m_mountType == "btrfs"_L1
                             || d->m_mountType == "xfs"_L1
                             || d->m_mountType == "bcachefs"_L1
                             || d->m_mountType == "ocfs2"_L1
                             || d->m_mountType == "zfs"_L1;
    /* clang-format on */

    switch (flag) {
    case SupportsChmod:
    case SupportsChown:
    case SupportsUTime:
    case SupportsSymlinks:
        return !isMsDos && !isNtfs && !isSmb; // it's amazing the number of things Microsoft filesystems don't support :)
    case CaseInsensitive:
        return isMsDos;
    case SupportsFileCloning:
        return clonesFiles;
    }
    return false;
}

KIOCORE_EXPORT QDebug operator<<(QDebug debug, const KMountPoint::Ptr &mp)
{
    QDebugStateSaver saver(debug);
    if (!mp) {
        debug << "QDebug operator<< called on a null KMountPoint::Ptr";
        return debug;
    }

    // clang-format off
    debug.nospace() << "KMountPoint ["
                    << "Mounted from: "  << mp->d->m_mountedFrom
                    << ", device name: " << mp->d->m_device
                    << ", mount point: " << mp->d->m_mountPoint
                    << ", mount type: "  << mp->d->m_mountType
                    << ", device id: "   << mp->d->m_deviceId
                    << ", mount id: "    << mp->d->m_mountId
                    <<']';

    // clang-format on
    return debug;
}
