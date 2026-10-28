/*
    SPDX-FileCopyrightText: 2000-2002 Stephan Kulow <coolo@kde.org>
    SPDX-FileCopyrightText: 2000-2002 David Faure <faure@kde.org>
    SPDX-FileCopyrightText: 2000-2002 Waldo Bastian <bastian@kde.org>
    SPDX-FileCopyrightText: 2006 Allan Sandfeld Jensen <sandfeld@kde.org>
    SPDX-FileCopyrightText: 2007 Thiago Macieira <thiago@kde.org>
    SPDX-FileCopyrightText: 2007 Christian Ehrlicher <ch.ehrlicher@gmx.de>
    SPDX-FileCopyrightText: 2021-2026 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

// The copying side of the file worker: FileProtocol::copy() and the helpers only it uses.

#include "batchcopypackets_p.h"
#include "file.h"
#include "kmountpoint_p.h"
#include "stat_unix.h"

#include "config-kioworker-file.h"

#if HAVE_POSIX_ACL
#include <../../aclhelpers_p.h>
#endif

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QScopeGuard>
#include <QThread>
#include <QUrl>
#include <qplatformdefs.h>

#include <bit>
#include <chrono>

#include <KLocalizedString>
#include <QDebug>
#include <kmountpoint.h>

#include <QDataStream>

#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <mutex>
#include <poll.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <utime.h>

#ifdef Q_OS_LINUX

#include <linux/fs.h>
#include <sys/ioctl.h>
#include <unistd.h>

#endif // Q_OS_LINUX

#if HAVE_COPY_FILE_RANGE
// sys/types.h must be included before unistd.h,
// and it needs to be included explicitly for FreeBSD
#include <sys/types.h>
#include <unistd.h>
#endif

#if HAVE_SENDFILE
#include <sys/sendfile.h>
#endif

#if HAVE_SYS_XATTR_H
#include <sys/xattr.h>
// BSD uses a different include
#elif HAVE_SYS_EXTATTR_H
#include <sys/types.h> // For FreeBSD, this must be before sys/extattr.h

#include <sys/extattr.h>
#endif

using namespace KIO;
using namespace std::chrono_literals;

static bool mountIsCifs(const KMountPoint::Ptr &mount)
{
    return mount && (mount->mountType() == QLatin1String("cifs") || mount->mountType() == QLatin1String("smb3"));
}

static bool isOnCifsMount(const QString &filePath)
{
    return mountIsCifs(KMountPoint::currentMountPointForPath(filePath));
}

// Whether the file that was looked at sits on a CIFS/SMB mount. On Linux the unique mount id comes from
// the stat that was made of it anyway, and is resolved through the KMountPoint cache, so neither a statfs
// nor a parse of the mount table is needed. Elsewhere and on older kernels the mount is looked up by path.
static bool isOnCifs(const StatStruct &buf, const QString &fallbackPath)
{
#if HAVE_STATX_MNT_ID_UNIQUE
    if (buf.stx_mask & STATX_MNT_ID_UNIQUE) {
        return mountIsCifs(KMountPoint::currentMountPointForUniqueId(stat_mnt_id(buf)));
    }
#else
    Q_UNUSED(buf);
#endif
    return isOnCifsMount(fallbackPath);
}

#if HAVE_SYS_XATTR_H || HAVE_SYS_EXTATTR_H
bool FileProtocol::copyXattrs(const int src_fd, const int dest_fd, XattrNamespaces namespaces)
{
    // Get the list of keys
    ssize_t listlen = 0;
    QByteArray keylist;
    while (true) {
        keylist.resize(listlen);
#if HAVE_SYS_XATTR_H && !defined(__stub_getxattr) && !defined(Q_OS_MAC)
        listlen = flistxattr(src_fd, keylist.data(), listlen);
#elif defined(Q_OS_MAC)
        listlen = flistxattr(src_fd, keylist.data(), listlen, 0);
#elif HAVE_SYS_EXTATTR_H
        listlen = extattr_list_fd(src_fd, EXTATTR_NAMESPACE_USER, listlen == 0 ? nullptr : keylist.data(), listlen);
#endif
        if (listlen > 0 && keylist.size() == 0) {
            continue;
        }
        if (listlen > 0 && keylist.size() > 0) {
            break;
        }
        if (listlen == -1 && errno == ERANGE) {
            listlen = 0;
            continue;
        }
        if (listlen == 0) {
            // qCDebug(KIO_FILE) << "the file doesn't have any xattr";
            return true;
        }
        Q_ASSERT_X(listlen == -1, "copyXattrs", "unexpected return value from listxattr");
        if (listlen == -1 && errno == ENOTSUP) {
            qCDebug(KIO_FILE) << "source filesystem does not support xattrs";
        }
        return false;
    }

    keylist.resize(listlen);

    // Linux and MacOS return a list of null terminated strings, each string = [data,'\0']
    // BSDs return a list of items, each item consisting of the size byte
    // prepended to the key = [size, data]
    auto keyPtr = keylist.cbegin();
    size_t keyLen;
    QByteArray value;

    // For each key
    while (keyPtr != keylist.cend()) {
        // Get size of the key
#if HAVE_SYS_XATTR_H
        keyLen = strlen(keyPtr);
        auto next_key = [&]() {
            keyPtr += keyLen + 1;
        };
#elif HAVE_SYS_EXTATTR_H
        keyLen = static_cast<unsigned char>(*keyPtr);
        keyPtr++;
        auto next_key = [&]() {
            keyPtr += keyLen;
        };
#endif
        QByteArray key(keyPtr, keyLen);
#if HAVE_SYS_XATTR_H && !defined(Q_OS_MAC)
        if ((namespaces == XattrNamespaces::User && !key.startsWith("user."))
            || (namespaces == XattrNamespaces::ExcludeAcl && key.startsWith("system.posix_acl_"))) {
            next_key();
            continue;
        }
#else
        Q_UNUSED(namespaces)
#endif

        // Get the value for key
        ssize_t valuelen = 0;
        do {
            value.resize(valuelen);
#if HAVE_SYS_XATTR_H && !defined(__stub_getxattr) && !defined(Q_OS_MAC)
            valuelen = fgetxattr(src_fd, key.constData(), value.data(), valuelen);
#elif defined(Q_OS_MAC)
            valuelen = fgetxattr(src_fd, key.constData(), value.data(), valuelen, 0, 0);
#elif HAVE_SYS_EXTATTR_H
            valuelen = extattr_get_fd(src_fd, EXTATTR_NAMESPACE_USER, key.constData(), valuelen == 0 ? nullptr : value.data(), valuelen);
#endif
            if (valuelen > 0 && value.size() == 0) {
                continue;
            }
            if (valuelen > 0 && value.size() > 0) {
                break;
            }
            if (valuelen == -1 && errno == ERANGE) {
                valuelen = 0;
                continue;
            }
            // happens when attr value is an empty string
            if (valuelen == 0) {
                break;
            }
            Q_ASSERT_X(valuelen == -1, "copyXattrs", "unexpected return value from getxattr");
            // Some other error, skip to the next attribute, most notably
            // - ENOTSUP: invalid (inaccassible) attribute namespace, e.g. with SELINUX
            break;
        } while (true);

        if (valuelen < 0) {
            // Skip to next attribute.
            next_key();
            continue;
        }

        // Write key:value pair on destination
#if HAVE_SYS_XATTR_H && !defined(__stub_getxattr) && !defined(Q_OS_MAC)
        ssize_t destlen = fsetxattr(dest_fd, key.constData(), value.constData(), valuelen, 0);
#elif defined(Q_OS_MAC)
        ssize_t destlen = fsetxattr(dest_fd, key.constData(), value.constData(), valuelen, 0, 0);
#elif HAVE_SYS_EXTATTR_H
        ssize_t destlen = extattr_set_fd(dest_fd, EXTATTR_NAMESPACE_USER, key.constData(), value.constData(), valuelen);
#endif
        if (destlen == -1 && errno == ENOTSUP) {
            qCDebug(KIO_FILE) << "Destination filesystem does not support xattrs";
            return false;
        }
        if (destlen == -1 && (errno == ENOSPC || errno == EDQUOT)) {
            return false;
        }

        next_key();
    }
    return true;
}
#endif // HAVE_SYS_XATTR_H || HAVE_SYS_EXTATTR_H

namespace
{
// One file of a batch copy command, which copies many local files in one worker command.
struct BatchCopyOp {
    int index; // position in the request
    QString src;
    QString dest;
};

// What became of one file of a batch. CopyOutcome is the result of the copy itself.
enum class BatchItemResult {
    Copied,
    Conflict, // the destination exists, the job resolves it
    Deferred, // this file failed, the job copies it on its own
    BatchFailed, // this file failed in a way that stops the whole batch
};

enum class CopyOutcome {
    Copied,
    Conflict,
    Failed, // errno is set
};

enum class CopyStage {
    OpenSource,
    OpenDest,
    Transfer,
    Publish, // renaming the finished ".part" over the destination
};

enum class ExistingDest {
    Refuse, // leave what is there alone and report a conflict
    Replace, // write a sibling ".part" and rename it over the destination once it is complete
    Truncate, // write over the file that is there, without a ".part"
};

enum class NewFilePermissions {
    FromSource, // the mode the source file carries
    SystemDefault, // what open() gives a new file, that is 0666 as the umask filters it
    Explicit, // the mode the request names
};

struct CopyRequest {
    ExistingDest existing = ExistingDest::Refuse;
    bool overwrite = false;
    NewFilePermissions permissions = NewFilePermissions::FromSource;
    mode_t explicitMode = 0; // the mode to set where permissions names Explicit
    bool preserveOwner = true; // carry over the source's user and group
    bool preserveAcl = true; // carry over the source's access ACL where an extended attribute does not already
    bool tryReflink = false; // offer the filesystem the chance to share extents (FICLONE) instead of copying
    // The largest window of written data after which its writeback is started. 0 leaves writeback
    // to the kernel.
    KIO::filesize_t writebackWindow = 0;
    // A file larger than the window is on the device, with its name and its times, before the copy
    // reports it done.
    bool flushWindowedFile = false;
};

struct CopyReport {
    CopyOutcome outcome = CopyOutcome::Copied;
    CopyStage stage = CopyStage::Transfer;
    int err = 0;
    bool readFailed = false; // a read error on the source, as against a write error on the destination
};

// An error that every next file of the batch would hit as well.
bool isFatalBatchCopyError(int err)
{
    switch (err) {
    case ENOSPC:
    case EDQUOT:
    case EROFS:
    case EIO:
    case ENXIO:
    case EMFILE:
    case ENFILE:
        return true;
    default:
        return false;
    }
}

// Smaller chunks measured ~25-30% slower on large cold copies.
static constexpr size_t s_copyChunk = 512 * 1024;
#if HAVE_COPY_FILE_RANGE
static constexpr size_t s_maxCopyChunk = 128 * 1024 * 1024;
// ZFS clones only whole records, up to 16 MiB and 1 MiB by default, and copies any other range. A
// server-side copy over NFS or SMB passes each call's range to the filesystem of the server.
// copy_file_range() calls start and end on this boundary, except at the end of the file, until a call is slow.
static constexpr size_t s_cloneAlignment = 8 * 1024 * 1024;
static constexpr std::chrono::nanoseconds s_copyLatencyTargetLower = 200ms;
static constexpr std::chrono::nanoseconds s_copyLatencyTargetUpper = 250ms;
static constexpr std::chrono::nanoseconds s_copyLatencyTarget = 225ms;

// Larger chunks copy faster over the network, but a cancel or a progress update waits for the chunk being copied.
// Shrinking in one step to the speed of the slow call keeps a sudden slowdown to one slow call.
// A short call, such as the end of a file, says nothing about a larger chunk.
// size stays a multiple of min.
struct AdaptiveChunk {
    size_t size;
    size_t min;
    size_t max;

    void update(std::chrono::nanoseconds elapsed, size_t copied)
    {
        if (elapsed < s_copyLatencyTargetLower) {
            if (copied == size) {
                size = qMin(size * 2, max);
            }
        } else if (elapsed > s_copyLatencyTargetUpper) {
            size = qMax(size_t(copied * s_copyLatencyTarget.count() / elapsed.count()) / min * min, min);
        }
    }
};
#endif

// Keeps the written data that the kernel has not written back to at most two windows. A helper thread
// writes back each full window while the copy fills the next one, and the copy waits only when the
// window before the one it hands over is not written back yet. Without this the whole file can sit in
// the page cache, which a slow device or a network filesystem then writes back in one go, and the
// writeback holds up other requests to the same filesystem meanwhile.
// Only the helper starts writeback. CIFS sends the data from the thread that starts the writeback, and
// it runs one writeback of a file at a time: a start that finds one running is dropped.
// A window holds about s_windowWriteback of writeback at the speed of the window before, so a request
// that waits for the data of the file waits about twice that long, on a slow link as on a fast one. On
// a network filesystem, any other request to the server also waits behind the window being sent.
// The first window is s_minWindow, and a window at most doubles the one before it.
static constexpr off_t s_minWindow = 1024 * 1024;
static constexpr std::chrono::milliseconds s_windowWriteback = 200ms;

// The start of the file stays in the page cache after its writeback, so the 16 KiB that
// QMimeDatabase reads to find its type by content come from memory while the device is busy.
[[maybe_unused]] static constexpr off_t s_cachedHead = 16 * 1024;

// How often a copy that waits for a window checks whether it was cancelled.
static constexpr std::chrono::milliseconds s_cancelCheck = 100ms;

struct WritebackWindow {
    int fd = -1;
    off_t maxSize = 0; // 0: the kernel writes back on its own
    off_t size = qMin(maxSize, s_minWindow);
    off_t windowStart = 0; // start of the window that the copy is writing
    off_t progressLimit = size; // the progress reported so far is at most this

    WritebackWindow(int destFd, off_t maxWindow, std::function<bool()> killed)
        : fd(destFd)
        , maxSize(maxWindow)
        , isKilled(std::move(killed))
    {
    }

    ~WritebackWindow()
    {
        if (!helper.joinable()) {
            return;
        }
        {
            std::lock_guard lock(shared->mutex);
            shared->stopping = true;
        }
        shared->changed.notify_all();
        // The writeback of a window cannot be interrupted. After a cancel, the helper finishes it on its
        // own instead of holding up the cancel.
        if (cancelled || (isKilled && isKilled())) {
            helper.detach();
        } else {
            helper.join();
        }
    }

    // written is the end of the data written so far. On failure errno is set, ECANCELED on cancel.
    bool advance([[maybe_unused]] off_t written)
    {
#if HAVE_SYNC_FILE_RANGE
        if (size == 0 || written - windowStart < size) {
            return true;
        }
        std::unique_lock lock(shared->mutex);
        if (!helper.joinable()) {
            // A descriptor of its own stays open when the helper outlives the copy after a cancel.
            const int helperFd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
            if (helperFd < 0) {
                return false;
            }
            helper = std::thread(&WritebackWindow::writeBack, shared, helperFd);
        }
        shared->pending.push_back({windowStart, written});
        shared->changed.notify_all();
        while (!shared->changed.wait_for(lock, s_cancelCheck, [this] {
            return shared->writtenBack >= windowStart || shared->error != 0;
        })) {
            if (isKilled && isKilled()) {
                cancelled = true;
                errno = ECANCELED;
                return false;
            }
        }
        if (shared->error != 0) {
            errno = shared->error;
            return false;
        }
        if (shared->lastWindowNs > 0) {
            resize(shared->lastWindowBytes, shared->lastWindowNs);
            shared->lastWindowNs = 0;
        }
        windowStart = written;
        progressLimit = qMax(progressLimit, shared->writtenBack + size);
#endif
        return true;
    }

    // The progress to report for written bytes: at most one window ahead of the data written back.
    // It stays at the end of a window until that window is handed over, so it never goes back, also
    // when the window shrinks.
    off_t progress(off_t written) const
    {
        return maxSize == 0 ? written : qMin(written, progressLimit);
    }

private:
    struct Range {
        off_t start;
        off_t end;
    };

    // What the copy and the helper share. The helper keeps it alive when it outlives the copy.
    struct Shared {
        std::mutex mutex{};
        std::condition_variable changed{};
        std::deque<Range> pending{}; // windows handed over and not written back yet
        off_t writtenBack = 0; // the data before this offset is written back
        int error = 0; // errno of a writeback that failed
        bool stopping = false;
        off_t lastWindowBytes = 0;
        qint64 lastWindowNs = 0; // time the helper took to write back its last window, 0 once used
    };

    std::function<bool()> isKilled;
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    std::thread helper{};
    bool cancelled = false;

    // Runs on the helper thread, which owns helperFd.
    static void writeBack([[maybe_unused]] std::shared_ptr<Shared> state, int helperFd)
    {
        const auto closeFd = qScopeGuard([helperFd] {
            ::close(helperFd);
        });
#if HAVE_SYNC_FILE_RANGE
        std::unique_lock lock(state->mutex);
        while (true) {
            state->changed.wait(lock, [&state] {
                return state->stopping || !state->pending.empty();
            });
            if (state->stopping) {
                return;
            }
            const Range range = state->pending.front();
            state->pending.pop_front();
            lock.unlock();

            QElapsedTimer timer;
            timer.start();
            constexpr unsigned writeAndWait = SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER;
            const int failure = ::sync_file_range(helperFd, range.start, range.end - range.start, writeAndWait) == 0 ? 0 : errno;
#if HAVE_FADVISE
            // The written-back pages leave the page cache, except those of the start of the file.
            const off_t dropStart = qMax(range.start, s_cachedHead);
            if (failure == 0 && dropStart < range.end) {
                ::posix_fadvise(helperFd, dropStart, range.end - dropStart, POSIX_FADV_DONTNEED);
            }
#endif
            const qint64 elapsedNs = qMax<qint64>(timer.nsecsElapsed(), 1);

            lock.lock();
            if (failure != 0) {
                state->error = failure;
            } else {
                state->writtenBack = range.end;
                state->lastWindowBytes = range.end - range.start;
                state->lastWindowNs = elapsedNs;
            }
            state->changed.notify_all();
            if (failure != 0) {
                return;
            }
        }
#endif
    }

    // writtenBackBytes took elapsedNs to write back.
    void resize(off_t writtenBackBytes, qint64 elapsedNs)
    {
        const double target = double(writtenBackBytes) * std::chrono::nanoseconds(s_windowWriteback).count() / double(elapsedNs);
        size = qBound(qMin(maxSize, s_minWindow), off_t(qMin(target, double(size) * 2)), maxSize);
    }
};

// size, from the caller's fstat, bounds the loop so it stops at EOF without an extra probing call.
// On cancel errno is ECANCELED; on failure errno is left set and readFailed, if given, says which
// end failed.
bool copyFds(int sourceFd,
             int destFd,
             [[maybe_unused]] KIO::filesize_t size,
             KIO::filesize_t &bytesCopied,
             const std::function<bool()> &isKilled,
             const std::function<void(KIO::filesize_t)> &onProgress = {},
             bool *readFailed = nullptr,
             KIO::filesize_t writebackWindow = 0)
{
    WritebackWindow window(destFd, off_t(writebackWindow), isKilled);
    const KIO::filesize_t progressBase = bytesCopied; // the running total before this file
#if HAVE_COPY_FILE_RANGE
    QElapsedTimer timer;
    timer.start();
    KIO::filesize_t copied = 0; // bytes copied for this file by copy_file_range or sendfile
    AdaptiveChunk cfrChunk{s_cloneAlignment, s_cloneAlignment, s_maxCopyChunk};
    // copy_file_range() fails with EXDEV between two filesystems, such as from the local disk to a
    // USB stick. sendfile() copies between any two files without the data going through user space.
    bool useSendfile = false;
    bool aligned = true;
    while (copied < size) {
        size_t want = size_t(qMin<KIO::filesize_t>(size - copied, cfrChunk.size));
        if (window.size > 0) {
            // A chunk larger than the window would leave more data than the window to write back.
            want = qMin(want, size_t(qMax(window.size, off_t(cfrChunk.min))));
        }
        if (aligned && copied + want < size) {
            // The largest power of two in the chunk keeps the calls on records of up to the chunk size
            // once it grows. After a short call, the next one goes back to the boundary.
            const size_t boundary = qMax(std::bit_floor(want), s_cloneAlignment);
            want = size_t((copied + want) / boundary * boundary - copied);
        }
        const auto copyStart = timer.durationElapsed();
#if HAVE_SENDFILE
        const ssize_t n = useSendfile ? ::sendfile(destFd, sourceFd, nullptr, want) : ::copy_file_range(sourceFd, nullptr, destFd, nullptr, want, 0);
#else
        const ssize_t n = ::copy_file_range(sourceFd, nullptr, destFd, nullptr, want, 0);
#endif
        const auto elapsed = timer.durationElapsed() - copyStart;
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
#if HAVE_SENDFILE
            // copy_file_range() cannot copy between these two files. Any other error, such as EIO or
            // ENOSPC, would fail sendfile() the same way.
            if (!useSendfile && (errno == EXDEV || errno == ENOSYS || errno == EOPNOTSUPP || errno == EINVAL)) {
                useSendfile = true;
                // Nothing to clone: small chunks keep a cancel quick on a slow destination.
                aligned = false;
                cfrChunk = AdaptiveChunk{s_copyChunk, s_copyChunk, s_maxCopyChunk};
                continue;
            }
#endif
            break; // fall back to read/write for the remainder
        }
        if (n == 0) {
            break; // unexpected early EOF (source shrank underneath us); finish via read/write
        }
        if (aligned && elapsed > s_copyLatencyTargetUpper) {
            // A clone takes milliseconds, so a slow call moves the data, such as over the network
            // between two NFS or SMB mounts. Small chunks then keep a cancel quick.
            aligned = false;
            cfrChunk.min = s_copyChunk;
        }
        cfrChunk.update(elapsed, size_t(n));
        copied += n;
        bytesCopied += n;
        if (!window.advance(off_t(copied))) {
            return false;
        }
        if (onProgress) {
            onProgress(progressBase + window.progress(off_t(copied)));
        }
        // Between chunks only, so a single-chunk file does no extra work.
        if (copied < size && isKilled()) {
            errno = ECANCELED;
            return false;
        }
    }
    if (copied >= size) {
        return true;
    }
#endif
    // The remainder copy_file_range did not handle, or the whole file where it is unavailable
    // (macOS, OpenBSD, older Linux). A short read or write is retried, not treated as a failure.
    QByteArray buffer(256 * 1024, Qt::Uninitialized);
#if HAVE_COPY_FILE_RANGE
    off_t fileEnd = off_t(copied);
#else
    off_t fileEnd = 0;
#endif
    while (true) {
        const ssize_t n = ::read(sourceFd, buffer.data(), buffer.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (readFailed) {
                *readFailed = true;
            }
            return false; // genuine read error
        }
        if (n == 0) {
            break; // end of file
        }
        if (isKilled()) {
            errno = ECANCELED;
            return false;
        }
        ssize_t written = 0;
        while (written < n) {
            const ssize_t w = ::write(destFd, buffer.data() + written, n - written);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (readFailed) {
                    *readFailed = false;
                }
                return false; // genuine write error
            }
            written += w;
        }
        bytesCopied += n;
        fileEnd += n;
        if (!window.advance(fileEnd)) {
            return false;
        }
        if (onProgress) {
            onProgress(progressBase + window.progress(fileEnd));
        }
    }
    return true;
}

struct DestDirGroup {
    gid_t createdGid = 0;
    bool imposedByDir = false;
};

// Runs with both fds still open, so the changes land on the file just written rather than on
// whatever the path resolves to now. Every step is best-effort and only warns.
void preserveAttrs([[maybe_unused]] int sourceFd,
                   int destFd,
                   const struct stat &st,
                   const CopyRequest &request,
                   bool destFreshlyCreated,
                   uid_t euid,
                   DestDirGroup destDirGroup)
{
    // The mode came back with the create, after the umask, a default ACL or the server. statx asks
    // for it alone, since fstat makes a network filesystem fetch the size and times after a write.
    // An overwritten file and the special bits still go through fchmod.
    if (request.permissions != NewFilePermissions::SystemDefault) {
        const mode_t mode = (request.permissions == NewFilePermissions::Explicit ? request.explicitMode : mode_t(st.st_mode)) & 07777;
        bool createdModeAlreadyCorrect = false;
        if (destFreshlyCreated && (mode & mode_t(07000)) == 0) {
#if HAVE_STATX
            struct statx created;
            createdModeAlreadyCorrect =
                ::statx(destFd, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, STATX_MODE, &created) == 0 && (created.stx_mode & 07777) == mode;
#else
            struct stat created;
            createdModeAlreadyCorrect = ::fstat(destFd, &created) == 0 && (created.st_mode & mode_t(07777)) == mode;
#endif
        }
        if (!createdModeAlreadyCorrect && ::fchmod(destFd, mode) != 0) {
            qCWarning(KIO_FILE) << "copy: could not preserve permissions:" << strerror(errno);
        }
    }

    // Access and modification time, with the dest still open (futimes/futimens need the fd).
#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD) || defined(Q_OS_HAIKU)
    struct timespec ut[2] = {st.st_atim, st.st_mtim}; // nanosecond precision
    if (::futimens(destFd, ut) != 0) {
#else
    struct timeval ut[2];
    ut[0].tv_sec = st.st_atime;
    ut[0].tv_usec = 0;
    ut[1].tv_sec = st.st_mtime;
    ut[1].tv_usec = 0;
    if (::futimes(destFd, ut) != 0) {
#endif
        qCWarning(KIO_FILE) << "copy: could not preserve timestamps:" << strerror(errno);
    }

    // Group first, then owner, so a non-root worker still sets the group before a denied owner
    // change. A file open() has just created may already have both; one written over has the user
    // and group it had before, so it needs the calls whatever the source carries.
    if (request.preserveOwner) {
        const bool groupComesFromDir = destDirGroup.imposedByDir;
        const bool groupAlreadyRight = groupComesFromDir || (destFreshlyCreated && st.st_gid == destDirGroup.createdGid);
        if (!groupAlreadyRight && ::fchown(destFd, -1 /*keep user*/, st.st_gid) != 0) {
            qCWarning(KIO_FILE) << "copy: could not preserve group:" << strerror(errno);
        }
        const bool ownerAlreadyRight = destFreshlyCreated && st.st_uid == euid;
        if (!ownerAlreadyRight && ::fchown(destFd, st.st_uid, -1 /*keep group*/) != 0) {
            qCWarning(KIO_FILE) << "copy: could not preserve owner:" << strerror(errno);
        }
    }

#if HAVE_POSIX_ACL && !HAVE_SYS_XATTR_H
    // Only where copyXattrs cannot: BSD extattr lists the USER namespace alone, so the ACL, a
    // system attribute, would not be copied. Where listxattr returns system.posix_acl_access this
    // would be a redundant get/set on every file.
    if (request.preserveAcl) {
        if (acl_t acl = acl_get_fd(sourceFd)) {
            if (FileProtocol::isExtendedACL(acl) && acl_set_fd(destFd, acl) != 0) {
                qCWarning(KIO_FILE) << "copy: could not preserve ACL:" << strerror(errno);
            }
            acl_free(acl);
        }
    }
#endif
}

using PreserveFn =
    std::function<void(int sourceFd, int destFd, const struct stat &st, const CopyRequest &request, bool destFreshlyCreated, DestDirGroup destDirGroup)>;

// The extended attributes go through the worker, which knows the namespace and ENOTSUP quirks.
PreserveFn makePreserveFn(FileProtocol *worker, uid_t euid)
{
    return [worker, euid](int sourceFd, int destFd, const struct stat &st, const CopyRequest &request, bool destFreshlyCreated, DestDirGroup destDirGroup) {
        preserveAttrs(sourceFd, destFd, st, request, destFreshlyCreated, euid, destDirGroup);
#if HAVE_SYS_XATTR_H || HAVE_SYS_EXTATTR_H
        const auto namespaces = request.preserveAcl ? FileProtocol::XattrNamespaces::All : FileProtocol::XattrNamespaces::ExcludeAcl;
        worker->copyXattrs(sourceFd, destFd, namespaces);
#else
        Q_UNUSED(worker)
#endif
    };
}

// A directory with the set-group-ID bit hands its own group to whatever is made in it, and that
// group is the one a copy into it is meant to keep.
DestDirGroup destDirGroupFor(int dirFd, gid_t egid)
{
    struct stat ds;
    if (::fstat(dirFd, &ds) == 0 && (ds.st_mode & S_ISGID)) {
        return {ds.st_gid, true};
    }
    return {egid, false};
}

// Names are relative to already-open directory fds, so a run of files in one directory does not
// have the kernel resolve the shared prefix again for each of them. A single copy passes AT_FDCWD
// and a full path.
CopyReport copyFileAt(int srcDirFd,
                      const QByteArray &srcName,
                      int destDirFd,
                      const QByteArray &destName,
                      DestDirGroup destDirGroup,
                      const CopyRequest &request,
                      KIO::filesize_t &bytesCopied,
                      const PreserveFn &preserve,
                      const std::function<bool()> &isKilled,
                      const std::function<void(KIO::filesize_t)> &onProgress = {})
{
    // O_NONBLOCK because opening a named pipe (mkfifo) blocks until another process opens the write
    // end, and a device node can block as well. This command is synchronous, so a blocked open
    // never reaches wasKilled() and the copy could not be cancelled.
    const int sourceFd = ::openat(srcDirFd, srcName.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (sourceFd < 0) {
        return {CopyOutcome::Failed, CopyStage::OpenSource, errno, false};
    }
    auto cleanupSourceFd = qScopeGuard([sourceFd] {
        const int e = errno; // close() may clobber errno, and the failure is what the caller reads
        ::close(sourceFd);
        errno = e;
    });
    struct stat st;
    if (::fstat(sourceFd, &st) != 0) {
        return {CopyOutcome::Failed, CopyStage::OpenSource, errno, false};
    }
    // What the listing found can have become a FIFO, a device or a directory since. The flag
    // stays set: it makes no difference to a regular file and clearing it costs an fcntl.
    if (!S_ISREG(st.st_mode)) {
        return {CopyOutcome::Failed, CopyStage::OpenSource, EINVAL, false};
    }
#if HAVE_FADVISE
    // Only for files large enough to gain from the read-ahead: measured cold on an SSD this saves
    // ~10-18% from ~16 MiB up and is noise below ~1 MiB. The same measurement showed the hint on
    // the destination makes no difference.
    if (KIO::filesize_t(st.st_size) > KIO::filesize_t(8 * s_copyChunk)) {
        ::posix_fadvise(sourceFd, 0, 0, POSIX_FADV_SEQUENTIAL);
    }
#endif
    const bool publishViaRename = (request.existing == ExistingDest::Replace);
    const QByteArray outName = publishViaRename ? (destName + ".part") : destName;

    // O_NOFOLLOW never writes through a symlink at the name, and O_EXCL is also the conflict check
    // for a copy that refuses to replace anything: one syscall, no race.
    const mode_t createMode = request.permissions == NewFilePermissions::Explicit ? (request.explicitMode & 07777)
        : request.permissions == NewFilePermissions::SystemDefault                ? mode_t(0666)
                                                                                  : mode_t(st.st_mode & 07777);
    const int oflags = O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | (request.existing == ExistingDest::Truncate ? O_TRUNC : O_EXCL);
    int destFd = ::openat(destDirFd, outName.constData(), oflags, createMode);
    if (destFd < 0 && errno == EEXIST && publishViaRename) {
        // A ".part" an earlier interrupted copy left behind: drop it and try once more.
        ::unlinkat(destDirFd, outName.constData(), 0);
        destFd = ::openat(destDirFd, outName.constData(), oflags, createMode);
    }
    if (destFd < 0) {
        const int err = errno;
        return {err == EEXIST ? CopyOutcome::Conflict : CopyOutcome::Failed, CopyStage::OpenDest, err, false};
    }
    auto cleanupDestFd = qScopeGuard([destFd] {
        const int e = errno;
        ::close(destFd);
        errno = e;
    });

    const KIO::filesize_t bytesBefore = bytesCopied; // where the running total goes back to

    // Until the copy is committed, any return from here on leaves no half-written file behind under
    // either name, and takes its bytes back off the total. Dismissed once the result is committed.
    auto cleanupOutput = qScopeGuard([&] {
        const int e = errno; // the failure is what the caller reads
        if (::unlinkat(destDirFd, outName.constData(), 0) != 0 && errno != ENOENT) {
            qCWarning(KIO_FILE) << "Could not delete partially copied file" << QFile::decodeName(outName);
        }
        errno = e;
        bytesCopied = bytesBefore;
    });
    bool cloned = false;
#ifdef FICLONE
    // Share the data blocks where the filesystem can, on any failure copy them.
    if (request.tryReflink && ::ioctl(destFd, FICLONE, sourceFd) != -1) {
        bytesCopied += KIO::filesize_t(st.st_size);
        cloned = true;
        if (onProgress) {
            onProgress(bytesCopied);
        }
    }
#endif
    bool destDeleteAttempted = false;
    bool readFailed = false;
    while (!cloned && !copyFds(sourceFd, destFd, st.st_size, bytesCopied, isKilled, onProgress, &readFailed, request.writebackWindow)) {
        const int err = errno;
        const bool diskFull = (err == ENOSPC || err == EDQUOT);
        if (diskFull && !readFailed && publishViaRename && !destDeleteAttempted) {
            // The file being replaced is still taking up the room the copy needs: free it and start
            // over, the descriptors have advanced.
            ::unlinkat(destDirFd, destName.constData(), 0);
            destDeleteAttempted = true;
            if (::lseek(sourceFd, 0, SEEK_SET) == 0 && ::lseek(destFd, 0, SEEK_SET) == 0 && ::ftruncate(destFd, 0) == 0) {
                bytesCopied = bytesBefore;
                continue;
            }
        }
        return {CopyOutcome::Failed, CopyStage::Transfer, err, readFailed};
    }

    if (isKilled()) {
        // The cancellation landed between the last chunk and here. The written file goes, and a
        // destination this copy was replacing is left as it was.
        return {CopyOutcome::Failed, CopyStage::Transfer, ECANCELED, false};
    }

    preserve(sourceFd, destFd, st, request, request.existing != ExistingDest::Truncate, destDirGroup); // both fds still open

    // The window has written back all but its last two windows, so this waits for those only.
    const bool flush = request.flushWindowedFile && request.writebackWindow > 0 && KIO::filesize_t(st.st_size) > request.writebackWindow;
    if (flush && ::fsync(destFd) != 0) {
        return {CopyOutcome::Failed, CopyStage::Transfer, errno, false};
    }

    if (publishViaRename && ::renameat(destDirFd, outName.constData(), destDirFd, destName.constData()) != 0) {
        return {CopyOutcome::Failed, CopyStage::Publish, errno, false};
    }
    // The entry of the file in the folder, under its final name.
    if (flush && ::fsync(destDirFd) != 0) {
        qCWarning(KIO_FILE) << "Could not flush the folder of" << QFile::decodeName(destName) << ":" << strerror(errno);
    }

    cleanupOutput.dismiss();
    return {CopyOutcome::Copied, CopyStage::Transfer, 0, false};
}

#ifdef Q_OS_LINUX
// The device number of the filesystem that holds fd, 0 when unknown. What the client already knows is
// enough, so the server of a network filesystem is not asked.
static quint64 deviceOf(int fd)
{
#if HAVE_STATX
    struct statx buf;
    if (::statx(fd, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, STATX_TYPE, &buf) == 0) {
        return makedev(buf.stx_dev_major, buf.stx_dev_minor);
    }
    return 0;
#else
    QT_STATBUF buf;
    return QT_FSTAT(fd, &buf) == 0 ? quint64(buf.st_dev) : 0;
#endif
}

// Whether a filesystem was mounted or unmounted since the last call. The kernel reports a change of
// /proc/self/mountinfo to poll() until the file is read again.
static bool mountTableChanged()
{
    static const int fd = ::open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return true;
    }
    pollfd event{.fd = fd, .events = POLLPRI, .revents = 0};
    if (::poll(&event, 1, 0) <= 0 || !(event.revents & (POLLPRI | POLLERR))) {
        return false;
    }
    char buffer[4096];
    ::lseek(fd, 0, SEEK_SET);
    while (::read(fd, buffer, sizeof(buffer)) > 0) { }
    return true;
}
#endif

// What a copy to a folder needs to know about the mount that holds it.
struct MountTraits {
    bool removable = false;
    bool cifs = false;
    bool slow = false;
};

// The traits of the mount that holds the folder. The mount table gives them, so the server of a
// network filesystem is not asked. They are kept for each mount, whose unique id is never given to
// another mount, or else for each device. Linux only.
static MountTraits mountTraitsFor([[maybe_unused]] int dirFd, [[maybe_unused]] const QString &dir)
{
#ifdef Q_OS_LINUX
    quint64 mountId = 0;
#if HAVE_STATX_MNT_ID_UNIQUE
    struct statx folder;
    if (::statx(dirFd, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, STATX_MNT_ID_UNIQUE, &folder) == 0 && (folder.stx_mask & STATX_MNT_ID_UNIQUE)) {
        mountId = folder.stx_mnt_id;
    }
#endif
    static QMutex traitsMutex;
    static QHash<quint64, MountTraits> traits; // by unique mount id
    // Without a unique mount id, as before Linux 6.8, by device number. A later mount can get the same
    // device number, so these are dropped whenever the mount table changes.
    static QHash<quint64, MountTraits> traitsByDevice;
    const quint64 device = mountId == 0 ? deviceOf(dirFd) : 0;
    {
        QMutexLocker locker(&traitsMutex);
        if (mountId != 0) {
            if (const auto it = traits.constFind(mountId); it != traits.cend()) {
                return *it;
            }
        } else {
            if (mountTableChanged()) {
                traitsByDevice.clear();
            }
            if (const auto it = traitsByDevice.constFind(device); device != 0 && it != traitsByDevice.cend()) {
                return *it;
            }
        }
    }

    const KMountPoint::Ptr mount = mountId != 0 ? KMountPoint::currentMountPointForUniqueId(mountId) : KMountPoint::currentMountPointForPath(dir);
    MountTraits found;
    if (mount) {
        found.removable = KIOPrivate::isOnRemovableDevice(*mount);
        found.cifs = mountIsCifs(mount);
        found.slow = mount->isOnRemoteStorage();
    }
    QMutexLocker locker(&traitsMutex);
    if (mountId != 0) {
        traits.insert(mountId, found);
    } else if (device != 0) {
        traitsByDevice.insert(device, found);
    }
    return found;
#else
    return {};
#endif
}

// Whether the folder is on a removable device, which can be unplugged once a copy reports it is done.
// Linux only, where syncfs() can flush the device.
bool isFolderOnRemovableDevice([[maybe_unused]] int dirFd, [[maybe_unused]] const QString &dir)
{
#ifdef Q_OS_LINUX
    if (qEnvironmentVariableIsSet("KIO_FILE_FORCE_REMOVABLE")) {
        return true;
    }
    return mountTraitsFor(dirFd, dir).removable;
#else
    return false;
#endif
}

struct WritebackPolicy {
    KIO::filesize_t window = 0; // see CopyRequest::writebackWindow
    bool flushWindowedFile = false; // see CopyRequest::flushWindowedFile
};

// How a copy to the folder writes its data back. A removable device takes long to write back a large
// file, and can be unplugged once the copy reports it is done, so a large file is flushed there. A
// network filesystem holds up other requests to the share while it writes a large file back. A local
// fixed disk writes back fast enough on its own.
WritebackPolicy writebackPolicyFor([[maybe_unused]] int destDirFd, [[maybe_unused]] const QString &destDir)
{
#if HAVE_SYNC_FILE_RANGE
    // The largest windows. On a fast link each window waits for the server to confirm the one before
    // it, so a larger window keeps more data in flight: with 2 ms of latency, SMB copies took 20%
    // longer with 16 MiB windows.
    constexpr KIO::filesize_t localWindow = 16 * 1024 * 1024;
    constexpr KIO::filesize_t smbWindow = 128 * 1024 * 1024;

    if (isFolderOnRemovableDevice(destDirFd, destDir)) {
        return {localWindow, true};
    }
    const MountTraits mount = mountTraitsFor(destDirFd, destDir);
    if (mount.cifs) {
        return {smbWindow, false};
    }
    // Any other filesystem that KMountPoint takes for slow: NFS, other network filesystems, and FUSE
    // filesystems not on a device, such as rclone. A FUSE filesystem that writes through leaves
    // nothing in the page cache, and its windows cost a call that has nothing to write.
    if (mount.slow) {
        return {localWindow, false};
    }
    return {};
#else
    return {};
#endif
}

} // namespace

struct DestinationWriteback::Private {
    Private(int fd, const WritebackPolicy &writebackPolicy, const QString &destFolder, std::function<bool()> isKilled)
        : policy(writebackPolicy)
        , window(fd, off_t(writebackPolicy.window), std::move(isKilled))
        , folder(destFolder)
    {
    }

    WritebackPolicy policy;
    WritebackWindow window;
    QString folder;
    bool fileFlushed = false;
};

DestinationWriteback::DestinationWriteback(int fd, const QString &folder, std::function<bool()> isKilled)
{
    WritebackPolicy policy;
    const int dirFd = ::open(QFile::encodeName(folder).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0) {
        policy = writebackPolicyFor(dirFd, folder);
        ::close(dirFd);
    }
    d = std::make_unique<Private>(fd, policy, folder, std::move(isKilled));
}

DestinationWriteback::~DestinationWriteback() = default;

bool DestinationWriteback::isActive() const
{
    return d->policy.window > 0;
}

bool DestinationWriteback::isRemovable() const
{
    return d->policy.flushWindowedFile;
}

bool DestinationWriteback::advance(off_t written)
{
    return d->window.advance(written);
}

bool DestinationWriteback::flushLargeFile(off_t size)
{
    // The window has written back all but its last two windows, so this waits for those only.
    if (!d->policy.flushWindowedFile || d->policy.window == 0 || KIO::filesize_t(size) <= d->policy.window) {
        return true;
    }
    if (::fsync(d->window.fd) != 0) {
        return false;
    }
    d->fileFlushed = true;
    return true;
}

void DestinationWriteback::flushFolder()
{
    if (!d->fileFlushed) {
        return;
    }
    const int dirFd = ::open(QFile::encodeName(d->folder).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0 || ::fsync(dirFd) != 0) {
        qCWarning(KIO_FILE) << "Could not flush the folder" << d->folder << ":" << strerror(errno);
    }
    if (dirFd >= 0) {
        ::close(dirFd);
    }
}

WorkerResult FileProtocol::flushRemovableFolder(const QString &folder)
{
    const int fd = ::open(QFile::encodeName(folder).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        // The folder that the copy just wrote to cannot be reached, as when the device is unplugged, so
        // the data may not be on it.
        return WorkerResult::fail(KIO::ERR_CANNOT_WRITE, folder);
    }
    const auto closeFd = qScopeGuard([fd] {
        ::close(fd);
    });
    if (!isFolderOnRemovableDevice(fd, folder)) {
        return WorkerResult::pass();
    }
#ifdef Q_OS_LINUX
    infoMessage(i18n("Writing the copied data to the device..."));
    if (::syncfs(fd) != 0) {
        const int err = errno;
        return WorkerResult::fail((err == ENOSPC || err == EDQUOT) ? KIO::ERR_DISK_FULL : KIO::ERR_CANNOT_WRITE, folder);
    }
    // Clear message once done to avoid "finished: writing copied data" notification.
    infoMessage(QString());
#endif
    return WorkerResult::pass();
}

namespace
{
// A folder held open by its path, while the files in it are copied.
class HeldDir
{
public:
    enum class HoldResult {
        Failed, // errno is set
        AlreadyHeld,
        Opened, // in place of the folder held before
    };

    HeldDir() = default;
    ~HeldDir()
    {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
    }
    Q_DISABLE_COPY_MOVE(HeldDir)

    HoldResult hold(const QString &dir)
    {
        if (m_fd >= 0 && dir == m_path) {
            return HoldResult::AlreadyHeld;
        }
        const int fd = ::open(QFile::encodeName(dir).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            return HoldResult::Failed;
        }
        if (m_fd >= 0) {
            ::close(m_fd);
        }
        m_fd = fd;
        m_path = dir;
        return HoldResult::Opened;
    }
    int fd() const
    {
        return m_fd;
    }

private:
    int m_fd = -1;
    QString m_path;
};

using KilledFn = std::function<bool()>;

// Copies the files of a batch one after the other, holding one source and one destination folder
// open at a time.
class BatchCopyEngine
{
public:
    using ItemStartFn = std::function<void(int index)>;
    using ItemResultFn = std::function<void(int index, BatchItemResult result)>;

    BatchCopyEngine(PreserveFn preserve, gid_t egid, KilledFn isKilled, const CopyRequest &request)
        : m_preserve(std::move(preserve))
        , m_egid(egid)
        , m_isKilled(std::move(isKilled))
        , m_request(request)
    {
    }
    // Called with the running byte total while a file is copied.
    void setProgressHook(std::function<void(KIO::filesize_t)> onProgress)
    {
        m_onProgress = std::move(onProgress);
    }
    // Returns the errno that stopped the batch, or 0 once every file was handled.
    int copyFiles(const QList<BatchCopyOp> &ops, const ItemStartFn &onItemStart, const ItemResultFn &onItemResult);
    // The bytes of the files copied so far.
    KIO::filesize_t bytesCopied() const
    {
        return m_bytesCopied;
    }
    // True once a file went to a folder on a removable device.
    bool copiedToRemovable() const
    {
        return m_copiedToRemovable;
    }

private:
    // False with errno set when dir cannot be opened.
    bool ensureSrcDir(const QString &dir)
    {
        return m_srcDir.hold(dir) != HeldDir::HoldResult::Failed;
    }
    bool ensureDestDir(const QString &dir)
    {
        const HeldDir::HoldResult result = m_destDir.hold(dir);
        if (result == HeldDir::HoldResult::Opened) {
            settleDestDir(dir);
        }
        return result != HeldDir::HoldResult::Failed;
    }
    // What the files copied to the folder just opened have in common.
    void settleDestDir(const QString &dir)
    {
        const int fd = m_destDir.fd();
        m_destDirGroup = destDirGroupFor(fd, m_egid);
        // The same writeback as copy().
        const WritebackPolicy writeback = writebackPolicyFor(fd, dir);
        m_request.writebackWindow = writeback.window;
        m_request.flushWindowedFile = writeback.flushWindowedFile;
        const bool removable = isFolderOnRemovableDevice(fd, dir);
        if (removable) {
            m_copiedToRemovable = true;
        }
        // Besides a removable device, writebackPolicyFor() only gives a window to a network or FUSE
        // mount.
        m_deferDestDir = writeback.window > 0 && !removable;
    }

    PreserveFn m_preserve; // applies the permissions, times, owner and ACL of the source to each copied file
    gid_t m_egid;
    KilledFn m_isKilled;
    std::function<void(KIO::filesize_t)> m_onProgress;
    KIO::filesize_t m_bytesCopied = 0;
    CopyRequest m_request; // the same for every file of the batch

    HeldDir m_srcDir;
    HeldDir m_destDir;
    bool m_copiedToRemovable = false;
    bool m_deferDestDir = false; // m_destDir is on a network or FUSE mount, the job copies its files
    DestDirGroup m_destDirGroup; // the group of a file created in m_destDir
};

// Whether the entry at the destination name may be replaced: a regular file or a symlink, which is
// looked at and not followed, and which is not the source file itself.
static bool isReplaceable(int srcDirFd, const QByteArray &srcName, int destDirFd, const QByteArray &destName)
{
    struct stat destSt;
    if (::fstatat(destDirFd, destName.constData(), &destSt, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT; // gone since the create failed: the replace creates it
    }
    if (!S_ISREG(destSt.st_mode) && !S_ISLNK(destSt.st_mode)) {
        return false;
    }
    struct stat srcSt;
    if (::fstatat(srcDirFd, srcName.constData(), &srcSt, 0) != 0) {
        return false;
    }
    return srcSt.st_dev != destSt.st_dev || srcSt.st_ino != destSt.st_ino;
}

int BatchCopyEngine::copyFiles(const QList<BatchCopyOp> &ops, const ItemStartFn &onItemStart, const ItemResultFn &onItemResult)
{
    for (const auto &op : ops) {
        if (m_isKilled()) {
            return ECANCELED;
        }
        const QFileInfo src(op.src);
        const QFileInfo dest(op.dest);

        errno = 0;
        if (!ensureSrcDir(src.path())) {
            onItemResult(op.index, BatchItemResult::Deferred);
            continue;
        }
        if (!ensureDestDir(dest.path())) {
            const int err = errno;
            if (isFatalBatchCopyError(err)) {
                onItemResult(op.index, BatchItemResult::BatchFailed);
                return err;
            }
            onItemResult(op.index, BatchItemResult::Deferred);
            continue;
        }
        if (m_deferDestDir) {
            onItemResult(op.index, BatchItemResult::Deferred);
            continue;
        }

        onItemStart(op.index);

        const QByteArray srcName = QFile::encodeName(src.fileName());
        const QByteArray destName = QFile::encodeName(dest.fileName());
        const auto copyWith = [&](const CopyRequest &request) {
            return copyFileAt(m_srcDir.fd(), srcName, m_destDir.fd(), destName, m_destDirGroup, request, m_bytesCopied, m_preserve, m_isKilled, m_onProgress);
        };
        CopyReport report = copyWith(m_request);
        if (report.outcome == CopyOutcome::Conflict && m_request.overwrite) {
            // A folder, a special file or the source itself at the name: the job copies this file
            // on its own.
            if (!isReplaceable(m_srcDir.fd(), srcName, m_destDir.fd(), destName)) {
                onItemResult(op.index, BatchItemResult::Deferred);
                continue;
            }
            // Replace writes a ".part" and renames it over the name, which replaces a symlink
            // rather than writing through it.
            CopyRequest replace = m_request;
            replace.existing = ExistingDest::Replace;
            report = copyWith(replace);
        }
        switch (report.outcome) {
        case CopyOutcome::Copied:
            onItemResult(op.index, BatchItemResult::Copied);
            break;
        case CopyOutcome::Conflict:
            onItemResult(op.index, BatchItemResult::Conflict);
            break;
        case CopyOutcome::Failed:
            if (report.err == ECANCELED) {
                return ECANCELED;
            }
            // A read error only concerns its own source file, such as a bad sector.
            if (!report.readFailed && isFatalBatchCopyError(report.err)) {
                onItemResult(op.index, BatchItemResult::BatchFailed);
                return report.err;
            }
            onItemResult(op.index, BatchItemResult::Deferred);
            break;
        }
    }
    return 0;
}

// The files of a request, in the order that the engine copies them: the files of one folder follow
// each other, so each folder is opened once. Each keeps its index in the request.
QList<BatchCopyOp> sortedBatchCopyOps(const KIO::BatchCopyRequest &request)
{
    QList<BatchCopyOp> ops;
    ops.reserve(request.files.size());
    for (int i = 0; i < request.files.size(); ++i) {
        ops.push_back({i, request.files.at(i).source, request.files.at(i).destination});
    }
    std::sort(ops.begin(), ops.end(), [](const BatchCopyOp &a, const BatchCopyOp &b) {
        return a.src < b.src;
    });
    return ops;
}

// Sends the progress of a batch to the job, at most one progress packet and one processedSize
// every 100 ms.
class BatchProgressReporter
{
public:
    explicit BatchProgressReporter(KIO::WorkerBase *worker)
        : m_worker(worker)
    {
    }
    // A file starts, after bytesDone bytes of the batch.
    void started(int index, KIO::filesize_t bytesDone)
    {
        m_inFlight = index;
        m_bytesDone = bytesDone;
        if (due()) {
            flush();
        }
    }
    void finished(int index)
    {
        m_finished.append(index);
    }
    // The byte total while a file is copied, at most one writeback window ahead of the data on disk.
    void copying(KIO::filesize_t bytesDone)
    {
        m_bytesDone = bytesDone;
        if (due()) {
            flush();
        }
    }
    // The last packet, with the files finished since the previous one and the exact byte total.
    void finish(KIO::filesize_t bytesDone)
    {
        m_inFlight = -1;
        m_bytesDone = bytesDone;
        flush();
    }

private:
    bool due() const
    {
        return !m_timer.isValid() || m_timer.hasExpired(100);
    }
    void flush()
    {
        m_worker->processedSize(m_bytesDone);
        if (m_inFlight < 0 && m_finished.isEmpty()) {
            return;
        }
        m_worker->data(KIO::writeBatchCopyPacket(KIO::BatchCopyProgress{m_inFlight, m_finished}));
        m_finished.clear();
        m_timer.restart();
    }

    KIO::WorkerBase *m_worker;
    KIO::filesize_t m_bytesDone = 0;
    QElapsedTimer m_timer;
    QList<qint32> m_finished;
    qint32 m_inFlight = -1;
};

// The result of the command, from the errno that stopped the engine. The files already copied stay.
WorkerResult batchCopyResult(int stopErrno)
{
    if (stopErrno == ECANCELED) {
        return WorkerResult::fail(KIO::ERR_USER_CANCELED, QString());
    }
    if (stopErrno != 0) {
        const int kioError = (stopErrno == ENOSPC || stopErrno == EDQUOT) ? KIO::ERR_DISK_FULL : KIO::ERR_CANNOT_WRITE;
        return WorkerResult::fail(kioError, QString::fromLocal8Bit(strerror(stopErrno)));
    }
    return WorkerResult::pass();
}

} // namespace

WorkerResult FileProtocol::batchCopy(QDataStream &stream)
{
    // See KIO::BatchCopyRequest and KIO::BatchCopyPacket.
    const std::optional<KIO::BatchCopyRequest> request = KIO::readBatchCopyRequest(stream);
    if (!request) {
        return WorkerResult::fail(KIO::ERR_INTERNAL, i18n("Malformed batch copy request"));
    }

    BatchCopyEngine engine(
        makePreserveFn(this, ::geteuid()),
        ::getegid(),
        [this] {
            return wasKilled();
        },
        CopyRequest{
            .overwrite = bool(request->flags & KIO::BatchCopyFlagOverwrite),
            .tryReflink = bool(request->flags & KIO::BatchCopyFlagReflink),
        });
    BatchProgressReporter progress(this);
    engine.setProgressHook([&](KIO::filesize_t bytesDone) {
        progress.copying(bytesDone);
    });

    QList<qint32> deferred; // indices deferred to the job
    // Sent with the first file to a removable device, so a cancelled job flushes too.
    bool flushAnnounced = false;
    const auto started = [&](int index) {
        if (!flushAnnounced && engine.copiedToRemovable()) {
            setMetaData(QStringLiteral("flush-destination"), QStringLiteral("true"));
            sendMetaData();
            flushAnnounced = true;
        }
        progress.started(index, engine.bytesCopied());
    };
    const auto handled = [&](int index, BatchItemResult result) {
        if (result == BatchItemResult::Copied) {
            progress.finished(index);
        } else {
            deferred.append(index);
        }
    };
    const int stopErrno = engine.copyFiles(sortedBatchCopyOps(*request), started, handled);
    progress.finish(engine.bytesCopied());

    // The job copies each deferred file on its own, and gets the conflict or the error then.
    data(KIO::writeBatchCopyPacket(KIO::BatchCopyAnswer{deferred}));
    return batchCopyResult(stopErrno);
}

WorkerResult FileProtocol::copy(const QUrl &_srcUrl, const QUrl &_destUrl, int _mode, JobFlags _flags)
{
    const QUrl srcUrl = localFileWithoutHostname(_srcUrl);
    const QUrl destUrl = localFileWithoutHostname(_destUrl);

    qCDebug(KIO_FILE) << "copy()" << srcUrl << "to" << destUrl << "mode=" << _mode;

    const QString src = srcUrl.toLocalFile();
    const QString dest = destUrl.toLocalFile();
    const QByteArray _src(QFile::encodeName(src));

    QT_STATBUF buffSrc;
    if (QT_STAT(_src.data(), &buffSrc) == -1) {
        if (errno == EACCES) {
            return WorkerResult::fail(KIO::ERR_ACCESS_DENIED, src);
        } else {
            return WorkerResult::fail(KIO::ERR_DOES_NOT_EXIST, src);
        }
    }

    if (S_ISDIR(buffSrc.st_mode)) {
        return WorkerResult::fail(KIO::ERR_IS_DIRECTORY, src);
    }
    if (S_ISFIFO(buffSrc.st_mode) || S_ISSOCK(buffSrc.st_mode)) {
        return WorkerResult::fail(KIO::ERR_CANNOT_OPEN_FOR_READING, src);
    }

    // Pin the destination directory with an O_DIRECTORY descriptor and do every
    // following step (filesystem-type probe, existence check, create, publish)
    // relative to it. Combined with O_NOFOLLOW on the file itself, the copy then
    // operates on the exact directory and name we checked, instead of re-resolving
    // the path each time and possibly following a symlink swapped in meanwhile.
    const QByteArray _destDir = QFile::encodeName(destUrl.adjusted(QUrl::RemoveFilename).toLocalFile());
    const QByteArray destName = QFile::encodeName(destUrl.fileName());
    int dfd = ::open(_destDir.isEmpty() ? "." : _destDir.constData(), O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        return WorkerResult::fail(errno == EACCES ? KIO::ERR_WRITE_ACCESS_DENIED : KIO::ERR_CANNOT_OPEN_FOR_WRITING, dest);
    }
    const auto closeDfd = qScopeGuard([&dfd] {
        ::close(dfd);
    });

    // Look at the destination without following a final symlink. The mount it is on is asked for at the
    // same time, so that the filesystem-type probe below costs nothing of its own.
    StatStruct buffDest;
    const auto lookAtDest = [&] {
        return LSTATAT(dfd, destName.constData(), &buffDest, KIO::StatBasic | KIO::StatInode | KIO::StatMountId) == 0;
    };
    // The error for a destination that is there and is not replaced.
    const auto existingDestError = [&] {
        if (stat_ino(buffDest) == buffSrc.st_ino && stat_dev(buffDest) == buffSrc.st_dev) {
            return KIO::ERR_IDENTICAL_FILES;
        }
        if (S_ISDIR(stat_mode(buffDest))) {
            return KIO::ERR_DIR_ALREADY_EXIST;
        }
        return KIO::ERR_FILE_ALREADY_EXIST;
    };

    // Without Overwrite, the create refuses a name that is taken (O_EXCL), and the destination is
    // looked at only then. Each look is a round trip on a network filesystem.
    const bool overwrite = _flags & KIO::Overwrite;
    ExistingDest existing = ExistingDest::Refuse; // nothing is there: the create has the name to itself
    if (overwrite && lookAtDest()) {
        if (const auto error = existingDestError(); error != KIO::ERR_FILE_ALREADY_EXIST) {
            return WorkerResult::fail(error, dest);
        }
        if (S_ISLNK(stat_mode(buffDest))) {
            // Overwriting a symlink: unlink it so we never write through it to its
            // target. The create below refuses (O_EXCL) a symlink racing back in.
            if (::unlinkat(dfd, destName.constData(), 0) != 0 && errno != ENOENT) {
                return WorkerResult::fail(KIO::ERR_CANNOT_DELETE_ORIGINAL, dest);
            }
        } else if (S_ISREG(stat_mode(buffDest))) {
            // Write to a sibling ".part" and atomically rename it over the target so
            // an interrupted copy never leaves the destination truncated. CIFS keeps
            // the historical in-place overwrite.
            existing = isOnCifs(buffDest, dest) ? ExistingDest::Truncate : ExistingDest::Replace;
        }
    }

    const auto srcSize = buffSrc.st_size;
    totalSize(srcSize);

    const bool slowTestMode = testMode && dest.contains(QLatin1String("slow"));

    // KIO passes -1 to keep the system default permissions. Comparing in mode_t width
    // also matches FreeBSD, where a 16-bit mode_t delivers the sentinel as (mode_t)-1.
    const bool defaultPermissions = mode_t(_mode) == mode_t(-1);

    CopyRequest request;
    request.existing = existing;
    request.permissions = defaultPermissions ? NewFilePermissions::SystemDefault : NewFilePermissions::Explicit;
    request.explicitMode = mode_t(_mode);
    request.preserveOwner = !defaultPermissions;
    // The ACL goes with the source's permissions, and an explicit mode of its own drops it.
    request.preserveAcl = defaultPermissions || (mode_t(_mode) & 07777) == (buffSrc.st_mode & 07777);
    request.tryReflink = !slowTestMode; // sharing the data is instant, and a slow copy is the point of the test mode
    const WritebackPolicy writeback = writebackPolicyFor(dfd, QFile::decodeName(_destDir.isEmpty() ? QByteArray(".") : _destDir));
    request.writebackWindow = writeback.window;
    request.flushWindowedFile = writeback.flushWindowedFile;

    const auto isKilled = [this] {
        return wasKilled();
    };
    // The test mode drags each chunk out, so a test has time to suspend or cancel a running copy.
    const auto onProgress = [this, slowTestMode](KIO::filesize_t copied) {
        processedSize(copied);
        if (slowTestMode) {
            QThread::msleep(50);
        }
    };

    KIO::filesize_t bytesCopied = 0;
    const CopyReport report = copyFileAt(AT_FDCWD,
                                         _src,
                                         dfd,
                                         destName,
                                         destDirGroupFor(dfd, ::getegid()),
                                         request,
                                         bytesCopied,
                                         makePreserveFn(this, ::geteuid()),
                                         isKilled,
                                         onProgress);

    switch (report.outcome) {
    case CopyOutcome::Copied:
        break;
    case CopyOutcome::Conflict:
        if (!overwrite && lookAtDest()) {
            return WorkerResult::fail(existingDestError(), dest);
        }
        // The name was free when the destination was looked at above, and is taken now.
        return WorkerResult::fail(KIO::ERR_FILE_ALREADY_EXIST, dest);
    case CopyOutcome::Failed:
        // A cancel can land on any step, and it is the answer whatever step that was. Only a
        // transfer that had started leaves a destination file for copyFileAt to have removed.
        if (report.err == ECANCELED) {
            if (report.stage == CopyStage::Transfer) {
                qCDebug(KIO_FILE) << "Clean dest file after KIO worker was killed:" << dest;
            }
            return WorkerResult::fail(KIO::ERR_USER_CANCELED, dest);
        }
        switch (report.stage) {
        case CopyStage::OpenSource:
            return WorkerResult::fail(KIO::ERR_CANNOT_OPEN_FOR_READING, src);
        case CopyStage::OpenDest:
            return WorkerResult::fail(report.err == EACCES ? KIO::ERR_WRITE_ACCESS_DENIED : KIO::ERR_CANNOT_OPEN_FOR_WRITING, dest);
        case CopyStage::Transfer:
            if (report.readFailed) {
                return WorkerResult::fail(KIO::ERR_CANNOT_READ, src);
            }
            return WorkerResult::fail((report.err == ENOSPC || report.err == EDQUOT) ? KIO::ERR_DISK_FULL : KIO::ERR_CANNOT_WRITE, dest);
        case CopyStage::Publish:
            qCWarning(KIO_FILE) << "Couldn't rename the copy of" << src << "over" << dest << "(" << strerror(report.err) << ")";
            return WorkerResult::fail(KIO::ERR_CANNOT_WRITE, dest);
        }
        break;
    }

    processedSize(srcSize);
    if (isFolderOnRemovableDevice(dfd, QFile::decodeName(_destDir.isEmpty() ? QByteArray(".") : _destDir))) {
        // The data of the copy is still in the page cache. The job asks for the flush of the folder
        // once its last file is copied.
        setMetaData(QStringLiteral("flush-destination"), QStringLiteral("true"));
    }
    return WorkerResult::pass();
}
