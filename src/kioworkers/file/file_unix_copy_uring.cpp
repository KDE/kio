/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2026 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

// The batch copy of the file worker through io_uring.

#include "file.h"
#include "file_unix_copy_p.h"

#include <QFileInfo>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <latch>
#include <liburing.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <vector>
// After sys/mman.h, whose macros it defines again with the same values.
#include <linux/mman.h> // struct cachestat, Linux 6.5

CopyRing *CopyRing::create()
{
    if (qEnvironmentVariable("KIO_BATCH_URING") == QLatin1String("0")) {
        return nullptr;
    }
    auto copyRing = std::make_unique<CopyRing>();
    copyRing->metadataPool.setMaxThreadCount(16);

    // Three requests per file at most in each stage.
    if (!copyRing->ring.setUp(unsigned(3 * depth))) {
        return nullptr;
    }
    // Every request of the copy has to be there.
    struct io_uring_probe *probe = io_uring_get_probe_ring(copyRing->ring.get());
    if (!probe) {
        return nullptr;
    }
    const int requiredOps[] = {IORING_OP_OPENAT, IORING_OP_STATX, IORING_OP_CLOSE, IORING_OP_READ, IORING_OP_WRITE, IORING_OP_FSYNC, IORING_OP_SYNC_FILE_RANGE};
    const bool supported = std::ranges::all_of(requiredOps, [probe](int op) {
        return io_uring_opcode_supported(probe, op);
    });
    io_uring_free_probe(probe);
    if (!supported || !copyRing->buffer.map(size_t(depth) * chunkSize)) {
        return nullptr;
    }
    return copyRing.release();
}

bool UringQueue::setUp(unsigned entries)
{
    m_setUp = io_uring_queue_init(entries, &m_ring, IORING_SETUP_SUBMIT_ALL) == 0 || io_uring_queue_init(entries, &m_ring, 0) == 0;
    return m_setUp;
}

UringQueue::~UringQueue()
{
    if (m_setUp) {
        io_uring_queue_exit(&m_ring);
    }
}

bool MappedBuffer::map(size_t size)
{
    void *memory = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        return false;
    }
    m_span = {static_cast<std::byte *>(memory), size};
    return true;
}

MappedBuffer::~MappedBuffer()
{
    if (!m_span.empty()) {
        ::munmap(m_span.data(), m_span.size());
    }
}

void CopyRingDeleter::operator()(CopyRing *ring) const
{
    delete ring;
}

namespace
{
// Copies the files of a batch through copyRing, a window at a time: up to depth files that share
// both folders. The stages of copyWindow put the requests of the whole window in flight at once.
class UringCopyEngine : public BatchCopyEngine
{
public:
    UringCopyEngine(CopyRing *copyRing, PreserveFn preserve, gid_t egid, KilledFn isKilled, const CopyRequest &request)
        : BatchCopyEngine(std::move(preserve), egid, std::move(isKilled), request)
        , m_copyRing(copyRing)
    {
    }

protected:
    int copyRun(std::span<const BatchCopyOp> run, const ItemStartFn &onItemStart, const ItemResultFn &onItemResult) override;
    void srcDirOpened(int dirFd, const QString &folder) override
    {
        m_srcSlow = mountTraitsFor(dirFd, folder).slow;
    }
    void destDirOpened(int dirFd, const QString &folder) override
    {
        // KIO_BATCH_URING_FORCE_SLOW=1 treats a local folder as a network one, with the writeback
        // window of NFS, to test those stages.
        static const bool forceSlow = qEnvironmentVariableIntValue("KIO_BATCH_URING_FORCE_SLOW") == 1;
        m_destSlow = forceSlow || mountTraitsFor(dirFd, folder).slow;
        if (forceSlow && m_request.writebackWindow == 0) {
            m_request.writebackWindow = 16 * 1024 * 1024;
        }
    }

private:
    // One file of a window, while copyWindow copies it.
    struct WindowFile {
        QByteArray srcName;
        QByteArray destName;
        UniqueFd srcFd;
        UniqueFd destFd;
        int err = 0; // the first failure, 0 when there is none
        bool readFailed = false; // err is a read error on the source
        bool conflict = false; // the destination exists
        bool counted = false; // its bytes are in m_bytesCopied
        bool created = false; // the window made the destination
        quint64 offset = 0; // the data copied through the ring
        bool retry = false; // a short transfer, stage 4 copies the file again
        bool syncing = false; // a sync_file_range of the file is in flight
        struct statx stx;
    };
    using WindowFiles = std::vector<WindowFile>;
    using CompletionFn = std::function<void(quint64 data, int res)>;

    // Copies up to depth files of a run, and reports each file. Returns the errno that stops the
    // batch, or 0.
    int copyWindow(std::span<const BatchCopyOp> window, const ItemStartFn &onItemStart, const ItemResultFn &onItemResult);
    // The stages of copyWindow. Those that use the ring return 0, or the errno of a ring that
    // failed once failWindow has handled it.
    int openSources(WindowFiles &files);
    int createDestinations(WindowFiles &files);
    int copyData(WindowFiles &files, KIO::filesize_t &reported);
    int writeBack(WindowFiles &files);
    // Returns the files that are ready for their metadata.
    std::vector<qsizetype> finishShortCopies(WindowFiles &files);
    void preserveMetadata(WindowFiles &files, const std::vector<qsizetype> &copied, KIO::filesize_t reported);
    int closeFiles(WindowFiles &files);
    // Returns the errno that stops the batch, or 0.
    int reportFiles(std::span<const BatchCopyOp> window, WindowFiles &files, const ItemStartFn &onItemStart, const ItemResultFn &onItemResult);
    // Fails every file not failed yet with ECANCELED, after a cancel.
    void markKilled(WindowFiles &files);
    int failWindow(WindowFiles &files, int err, const CompletionFn &lateDone = {});
    void discard(WindowFile &f);
    // Between two local folders the opens are plain calls, and a cached source can skip the ring.
    bool bothLocal() const
    {
        return !m_srcSlow && !m_destSlow;
    }

    // Submits the queued requests and hands each completion to onCompletion with its user_data and
    // result. Returns 0, or the errno of a ring that failed.
    int submitAndReap(unsigned queued, const CompletionFn &onCompletion);
    // Submits the queued requests, 0 or an errno.
    int submitQueued(unsigned queued);
    // Waits for the next completion, checking for a cancel every s_cancelCheck. A cancel cancels
    // the requests in flight once and sets m_windowKilled. Returns 0 or an errno.
    int waitCompletion(struct io_uring_cqe **cqe);
    // Queues a request that cancels every request in the ring. False when the ring is full.
    bool queueCancelAll();

    CopyRing *m_copyRing;
    bool m_windowKilled = false;
    unsigned m_ringOutstanding = 0; // requests submitted whose completion is not reaped yet
    bool m_destSlow = false; // m_destDir is on a network or other slow mount
    bool m_srcSlow = false; // m_srcDir is on a network or other slow mount
};

int UringCopyEngine::copyRun(std::span<const BatchCopyOp> run, const ItemStartFn &onItemStart, const ItemResultFn &onItemResult)
{
    for (size_t first = 0; first < run.size(); first += CopyRing::depth) {
        if (m_isKilled()) {
            return ECANCELED;
        }
        if (const int err = copyWindow(run.subspan(first, std::min<size_t>(CopyRing::depth, run.size() - first)), onItemStart, onItemResult)) {
            return err;
        }
    }
    return 0;
}

// True when every page of the file is in the page cache. A kernel older than 6.5 has no cachestat
// and gets false, after which it is not asked again.
static bool isFullyCached(int fd, quint64 size)
{
#ifdef SYS_cachestat
    static std::atomic<bool> unsupported{false};
    if (unsupported) {
        return false;
    }
    struct cachestat_range range = {0, 0}; // to the end of the file
    struct cachestat cached = {};
    if (::syscall(SYS_cachestat, fd, &range, &cached, 0) != 0) {
        if (errno == ENOSYS) {
            unsupported = true;
        }
        return false;
    }
    static const quint64 pageSize = quint64(::sysconf(_SC_PAGESIZE));
    return cached.nr_cache >= (size + pageSize - 1) / pageSize;
#else
    Q_UNUSED(fd)
    Q_UNUSED(size)
    return false;
#endif
}

int UringCopyEngine::submitQueued(unsigned queued)
{
    // A request that fails while it is read, such as an open of an empty name, can stop the
    // submission there. The ones after it are still queued and go with the next call.
    unsigned submitted = 0;
    while (submitted < queued) {
        const int ret = io_uring_submit(m_copyRing->ring.get());
        if (ret == -EINTR) {
            continue;
        }
        if (ret <= 0) {
            return ret < 0 ? -ret : EIO;
        }
        submitted += unsigned(ret);
        m_ringOutstanding += unsigned(ret);
    }
    return 0;
}

int UringCopyEngine::submitAndReap(unsigned queued, const CompletionFn &onCompletion)
{
    if (queued == 0) {
        return 0;
    }
    if (const int err = submitQueued(queued)) {
        return err;
    }
    for (unsigned n = 0; n < queued; ++n) {
        struct io_uring_cqe *cqe = nullptr;
        if (const int err = waitCompletion(&cqe)) {
            return err;
        }
        onCompletion(io_uring_cqe_get_data64(cqe), cqe->res);
        io_uring_cqe_seen(m_copyRing->ring.get(), cqe);
        --m_ringOutstanding;
    }
    return 0;
}

// The completion of the request that cancels the others carries this tag, and is not handed on.
static constexpr quint64 s_cancelTag = ~quint64(0) - 1;

bool UringCopyEngine::queueCancelAll()
{
    struct io_uring_sqe *sqe = io_uring_get_sqe(m_copyRing->ring.get());
    if (!sqe) {
        return false;
    }
    io_uring_prep_cancel64(sqe, 0, IORING_ASYNC_CANCEL_ANY);
    io_uring_sqe_set_data64(sqe, s_cancelTag);
    return true;
}

int UringCopyEngine::waitCompletion(struct io_uring_cqe **cqe)
{
    while (true) {
        struct __kernel_timespec timeout = {0, std::chrono::nanoseconds(s_cancelCheck).count()};
        const int ret = io_uring_wait_cqe_timeout(m_copyRing->ring.get(), cqe, &timeout);
        if (ret == -EINTR) {
            continue;
        }
        if (ret == -ETIME) {
            if (!m_windowKilled && m_isKilled()) {
                m_windowKilled = true;
                if (queueCancelAll()) {
                    submitQueued(1);
                }
            }
            continue;
        }
        if (ret < 0) {
            return -ret;
        }
        if (io_uring_cqe_get_data64(*cqe) == s_cancelTag) {
            io_uring_cqe_seen(m_copyRing->ring.get(), *cqe);
            --m_ringOutstanding;
            continue;
        }
        return 0;
    }
}

// The files of one window go through the ring a stage at a time, so on a network filesystem the
// requests of a stage wait for the server together. io_uring has no request for the metadata.
int UringCopyEngine::copyWindow(std::span<const BatchCopyOp> window, const ItemStartFn &onItemStart, const ItemResultFn &onItemResult)
{
    WindowFiles files(window.size());
    for (size_t i = 0; i < window.size(); ++i) {
        files[i].srcName = QFile::encodeName(QFileInfo(window[i].src).fileName());
        files[i].destName = QFile::encodeName(QFileInfo(window[i].dest).fileName());
    }

    // After a cancel the files go no further, and are taken back after the close.
    m_windowKilled = false;
    if (const int err = openSources(files)) {
        return err;
    }
    markKilled(files);
    if (const int err = createDestinations(files)) {
        return err;
    }
    markKilled(files);
    KIO::filesize_t reported = m_bytesCopied;
    if (const int err = copyData(files, reported)) {
        return err;
    }
    markKilled(files);
    if (m_destSlow) {
        if (const int err = writeBack(files)) {
            return err;
        }
    }
    markKilled(files);
    preserveMetadata(files, finishShortCopies(files), reported);
    if (const int err = closeFiles(files)) {
        return err;
    }
    return reportFiles(window, files, onItemStart, onItemResult);
}

void UringCopyEngine::markKilled(WindowFiles &files)
{
    // Between two stages nothing is in flight, so a cancel that no wait has seen applies here.
    if (!m_windowKilled && m_isKilled()) {
        m_windowKilled = true;
    }
    if (!m_windowKilled) {
        return;
    }
    for (WindowFile &f : files) {
        if (f.err == 0) {
            f.err = ECANCELED;
        }
    }
}

// Cancels the requests of the window and deletes its copies, which the caller then copies one
// by one. Opens still queued complete through lateDone, and files closes every descriptor.
int UringCopyEngine::failWindow(WindowFiles &files, int err, const CompletionFn &lateDone)
{
    m_copyRing->broken = true;
    queueCancelAll();
    const int submitted = io_uring_submit(m_copyRing->ring.get());
    if (submitted > 0) {
        m_ringOutstanding += unsigned(submitted);
    }
    while (m_ringOutstanding > 0) {
        struct io_uring_cqe *cqe = nullptr;
        const int ret = io_uring_wait_cqe(m_copyRing->ring.get(), &cqe);
        if (ret == -EINTR) {
            continue;
        }
        if (ret < 0) {
            break; // the ring itself failed, nothing more completes
        }
        const quint64 data = io_uring_cqe_get_data64(cqe);
        if (data != s_cancelTag && lateDone) {
            lateDone(data, cqe->res);
        }
        io_uring_cqe_seen(m_copyRing->ring.get(), cqe);
        --m_ringOutstanding;
    }
    m_ringOutstanding = 0;
    for (WindowFile &f : files) {
        if (f.created) {
            ::unlinkat(m_destDir.fd(), f.destName.constData(), 0);
        }
        if (f.counted) {
            m_bytesCopied -= f.stx.stx_size;
        }
    }
    return err;
}

// Stage 1: the sources. statx by name follows a symlink the way open does.
int UringCopyEngine::openSources(WindowFiles &files)
{
    const qsizetype count = qsizetype(files.size());
    auto sourceDone = [&](quint64 data, int res) {
        WindowFile &f = files[data / 2];
        if (data % 2 == 0 && res >= 0) {
            f.srcFd.reset(res);
        } else if (res < 0 && f.err == 0) {
            f.err = -res;
        }
    };
    unsigned queued = 0;
    for (qsizetype i = 0; i < count; ++i) {
        if (bothLocal()) {
            const int fd = ::openat(m_srcDir.fd(), files[i].srcName.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            sourceDone(quint64(i) * 2, fd >= 0 ? fd : -errno);
            if (fd >= 0) {
                sourceDone(quint64(i) * 2 + 1, ::statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &files[i].stx) == 0 ? 0 : -errno);
            }
            continue;
        }
        struct io_uring_sqe *sqe = io_uring_get_sqe(m_copyRing->ring.get());
        io_uring_prep_openat(sqe, m_srcDir.fd(), files[i].srcName.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0);
        io_uring_sqe_set_data64(sqe, quint64(i) * 2);
        sqe = io_uring_get_sqe(m_copyRing->ring.get());
        io_uring_prep_statx(sqe, m_srcDir.fd(), files[i].srcName.constData(), 0, STATX_BASIC_STATS, &files[i].stx);
        io_uring_sqe_set_data64(sqe, quint64(i) * 2 + 1);
        queued += 2;
    }
    if (const int err = submitAndReap(queued, sourceDone)) {
        return failWindow(files, err, sourceDone);
    }
    return 0;
}

// Stage 2: the destinations, created with the mode of their source. O_EXCL is the conflict check.
int UringCopyEngine::createDestinations(WindowFiles &files)
{
    const qsizetype count = qsizetype(files.size());
    auto destDone = [&](quint64 data, int res) {
        WindowFile &f = files[data];
        if (res >= 0) {
            f.destFd.reset(res);
            f.created = true;
        } else if (res == -EEXIST) {
            f.conflict = true;
        } else {
            f.err = -res;
        }
    };
    unsigned queued = 0;
    for (qsizetype i = 0; i < count; ++i) {
        WindowFile &f = files[i];
        if (f.err != 0) {
            continue;
        }
        if (!S_ISREG(f.stx.stx_mode)) {
            f.err = EINVAL;
            continue;
        }
        const int flags = O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_EXCL;
        if (bothLocal()) {
            const int fd = ::openat(m_destDir.fd(), f.destName.constData(), flags, f.stx.stx_mode & 07777);
            destDone(quint64(i), fd >= 0 ? fd : -errno);
            continue;
        }
        struct io_uring_sqe *sqe = io_uring_get_sqe(m_copyRing->ring.get());
        io_uring_prep_openat(sqe, m_destDir.fd(), f.destName.constData(), flags, f.stx.stx_mode & 07777);
        io_uring_sqe_set_data64(sqe, quint64(i));
        ++queued;
    }
    if (const int err = submitAndReap(queued, destDone)) {
        return failWindow(files, err, destDone);
    }
    return 0;
}

// Stage 3: the data, a chunk at a time through the slot of each file, a read linked to its
// write. With a writeback window, the write that ends a window is linked to a sync_file_range.
int UringCopyEngine::copyData(WindowFiles &files, KIO::filesize_t &reported)
{
    const qsizetype count = qsizetype(files.size());
    enum ChunkRequest : quint64 {
        ChunkRead,
        ChunkWrite,
        ChunkSync,
        ChunkRequests
    };
    unsigned queued = 0;
    unsigned inflight = 0;
    quint64 syncWindow = 0;
    if (m_request.writebackWindow > 0) {
        syncWindow = qMax<quint64>(CopyRing::chunkSize, m_request.writebackWindow / quint64(count) / CopyRing::chunkSize * CopyRing::chunkSize);
    }
    auto chunkLength = [&](qsizetype i) {
        return unsigned(qMin<quint64>(CopyRing::chunkSize, files[i].stx.stx_size - files[i].offset));
    };
    auto queueChunk = [&](qsizetype i) {
        WindowFile &f = files[i];
        std::byte *const slot = m_copyRing->buffer.span().subspan(size_t(i) * CopyRing::chunkSize, CopyRing::chunkSize).data();
        const unsigned length = chunkLength(i);
        const quint64 end = f.offset + length;
        struct io_uring_sqe *sqe = io_uring_get_sqe(m_copyRing->ring.get());
        io_uring_prep_read(sqe, f.srcFd.get(), slot, length, f.offset);
        io_uring_sqe_set_flags(sqe, IOSQE_IO_LINK);
        io_uring_sqe_set_data64(sqe, quint64(i) * ChunkRequests + ChunkRead);
        sqe = io_uring_get_sqe(m_copyRing->ring.get());
        io_uring_prep_write(sqe, f.destFd.get(), slot, length, f.offset);
        io_uring_sqe_set_data64(sqe, quint64(i) * ChunkRequests + ChunkWrite);
        queued += 2;
        inflight += 2;
        // The last window of a file is left to the fsync of stage 3b.
        if (syncWindow > 0 && end < f.stx.stx_size && end % syncWindow == 0) {
            io_uring_sqe_set_flags(sqe, sqe->flags | IOSQE_IO_LINK);
            sqe = io_uring_get_sqe(m_copyRing->ring.get());
            constexpr unsigned writeAndWait = SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER;
            io_uring_prep_sync_file_range(sqe, f.destFd.get(), unsigned(syncWindow), end - syncWindow, writeAndWait);
            io_uring_sqe_set_data64(sqe, quint64(i) * ChunkRequests + ChunkSync);
            f.syncing = true;
            ++queued;
            ++inflight;
        }
    };
    // Reported as the chunks are written, so a window of large files shows progress. Stage 4b
    // reports again only past what this reached.
    KIO::filesize_t windowWritten = 0;
    auto queueNext = [&](qsizetype i) {
        WindowFile &f = files[i];
        if (f.offset >= f.stx.stx_size) {
            return;
        }
        if (m_isKilled()) {
            f.err = ECANCELED;
            return;
        }
        queueChunk(i);
    };
    // A short read or write, or a request cancelled by the one it is linked to, stops the chunks of
    // the file, and stage 4 copies it again. A failed writeback fails the file.
    auto chunkDone = [&](quint64 data, int res) {
        const qsizetype i = qsizetype(data / ChunkRequests);
        WindowFile &f = files[i];
        if (f.retry || f.err != 0) {
            return;
        }
        switch (data % ChunkRequests) {
        case ChunkRead:
            if (res < 0 || unsigned(res) != chunkLength(i)) {
                f.retry = true;
            }
            return;
        case ChunkWrite:
            if (res < 0 || unsigned(res) != chunkLength(i)) {
                f.retry = true;
                return;
            }
            f.offset += quint64(res);
            windowWritten += KIO::filesize_t(res);
            if (m_onProgress && m_bytesCopied + windowWritten > reported) {
                reported = m_bytesCopied + windowWritten;
                m_onProgress(reported);
            }
            if (!f.syncing) {
                queueNext(i);
            }
            return;
        case ChunkSync:
            f.syncing = false;
            if (res < 0) {
                f.err = -res;
                return;
            }
            queueNext(i);
            return;
        }
    };
    for (qsizetype i = 0; i < count; ++i) {
        WindowFile &f = files[i];
        if (!f.destFd.isValid() || f.stx.stx_size == 0 || f.err != 0) {
            continue;
        }
#ifdef FICLONE
        if (m_request.tryReflink && ::ioctl(f.destFd.get(), FICLONE, f.srcFd.get()) != -1) {
            continue;
        }
#endif
        if (bothLocal() && qint64(f.stx.stx_size) < CopyRing::cachedCopyMaxSize && isFullyCached(f.srcFd.get(), f.stx.stx_size)) {
            KIO::filesize_t ignored = 0;
            if (!copyFds(f.srcFd.get(), f.destFd.get(), f.stx.stx_size, ignored, m_isKilled)) {
                f.err = errno;
            }
            continue;
        }
        queueChunk(i);
    }
    while (inflight > 0) {
        if (const int err = submitQueued(queued)) {
            return failWindow(files, err);
        }
        queued = 0;
        struct io_uring_cqe *cqe = nullptr;
        if (const int err = waitCompletion(&cqe)) {
            return failWindow(files, err);
        }
        // Every completion already posted, then one submission for the chunks they queued.
        unsigned head;
        unsigned seen = 0;
        io_uring_for_each_cqe(m_copyRing->ring.get(), head, cqe)
        {
            ++seen;
            --m_ringOutstanding;
            const quint64 data = io_uring_cqe_get_data64(cqe);
            if (data == s_cancelTag) {
                continue;
            }
            chunkDone(data, cqe->res);
            --inflight;
        }
        io_uring_cq_advance(m_copyRing->ring.get(), seen);
    }
    return 0;
}

// Stage 3b, on a network mount: write back the data, which futimens would otherwise send for
// each file in turn. A failed write shows up here.
int UringCopyEngine::writeBack(WindowFiles &files)
{
    const qsizetype count = qsizetype(files.size());
    unsigned queued = 0;
    for (qsizetype i = 0; i < count; ++i) {
        const WindowFile &f = files[i];
        if (!f.destFd.isValid() || f.stx.stx_size == 0 || f.retry || f.err != 0) {
            continue;
        }
        struct io_uring_sqe *sqe = io_uring_get_sqe(m_copyRing->ring.get());
        io_uring_prep_fsync(sqe, f.destFd.get(), IORING_FSYNC_DATASYNC);
        io_uring_sqe_set_data64(sqe, quint64(i));
        ++queued;
    }
    if (const int err = submitAndReap(queued, [&](quint64 data, int res) {
            if (res < 0 && files[data].err == 0) {
                files[data].err = -res;
            }
        })) {
        return failWindow(files, err);
    }
    return 0;
}

// Stage 4: what a short transfer left, one file at a time.
std::vector<qsizetype> UringCopyEngine::finishShortCopies(WindowFiles &files)
{
    const qsizetype count = qsizetype(files.size());
    std::vector<qsizetype> copied;
    copied.reserve(size_t(count));
    for (qsizetype i = 0; i < count; ++i) {
        WindowFile &f = files[i];
        if (!f.destFd.isValid() || f.err != 0) {
            continue;
        }
        if (f.retry) {
            KIO::filesize_t ignored = 0;
            if (::lseek(f.srcFd.get(), 0, SEEK_SET) != 0 || ::lseek(f.destFd.get(), 0, SEEK_SET) != 0 || ::ftruncate(f.destFd.get(), 0) != 0
                || !copyFds(f.srcFd.get(), f.destFd.get(), f.stx.stx_size, ignored, m_isKilled, {}, &f.readFailed)) {
                f.err = errno;
                continue;
            }
        }
        copied.push_back(i);
    }
    return copied;
}

// Stage 4b: the metadata, on the pool of the ring for a slow destination, else in turn.
void UringCopyEngine::preserveMetadata(WindowFiles &files, const std::vector<qsizetype> &copied, KIO::filesize_t reported)
{
    auto preserveFile = [this, &files](qsizetype i) {
        const WindowFile &f = files[i];
        struct stat st = {};
        st.st_mode = f.stx.stx_mode;
        st.st_uid = f.stx.stx_uid;
        st.st_gid = f.stx.stx_gid;
        st.st_size = off_t(f.stx.stx_size);
        st.st_atim = {time_t(f.stx.stx_atime.tv_sec), long(f.stx.stx_atime.tv_nsec)};
        st.st_mtim = {time_t(f.stx.stx_mtime.tv_sec), long(f.stx.stx_mtime.tv_nsec)};
        m_preserve(f.srcFd.get(), f.destFd.get(), st, m_request, true, m_destDirGroup);
    };
    if (m_destSlow && copied.size() > 1) {
        // A latch rather than waitForDone(), which also stops the threads of the pool.
        std::latch done(std::ptrdiff_t(copied.size()));
        for (const qsizetype i : copied) {
            m_copyRing->metadataPool.start([&preserveFile, &done, i] {
                preserveFile(i);
                done.count_down();
            });
        }
        done.wait();
    } else {
        for (const qsizetype i : copied) {
            preserveFile(i);
        }
    }
    for (const qsizetype i : copied) {
        m_bytesCopied += files[i].stx.stx_size;
        files[i].counted = true;
        if (m_onProgress && m_bytesCopied > reported) {
            m_onProgress(m_bytesCopied);
        }
    }
}

// Stage 5: close everything. A network filesystem can report a failed write only here, and a
// descriptor whose close is queued belongs to the ring.
int UringCopyEngine::closeFiles(WindowFiles &files)
{
    const qsizetype count = qsizetype(files.size());
    unsigned queued = 0;
    for (qsizetype i = 0; i < count; ++i) {
        for (UniqueFd *fd : {&files[i].srcFd, &files[i].destFd}) {
            if (fd->isValid()) {
                struct io_uring_sqe *sqe = io_uring_get_sqe(m_copyRing->ring.get());
                io_uring_prep_close(sqe, fd->release());
                io_uring_sqe_set_data64(sqe, quint64(i) * 2 + (fd == &files[i].destFd ? 1 : 0));
                ++queued;
            }
        }
    }
    if (const int err = submitAndReap(queued, [&](quint64 data, int res) {
            WindowFile &f = files[data / 2];
            if (data % 2 == 1 && res < 0 && f.err == 0) {
                f.err = -res;
            }
        })) {
        return failWindow(files, err);
    }
    return 0;
}

// A file that failed after its destination was made leaves nothing behind.
void UringCopyEngine::discard(WindowFile &f)
{
    if (f.created && ::unlinkat(m_destDir.fd(), f.destName.constData(), 0) != 0 && errno != ENOENT) {
        qCWarning(KIO_FILE) << "Could not delete partially copied file" << QFile::decodeName(f.destName);
    }
    f.created = false;
    if (f.counted) {
        m_bytesCopied -= f.stx.stx_size;
        f.counted = false;
    }
}

// Reports each file. From the file that stops the batch on, the copies of the window are taken
// back too, since they are never reported.
int UringCopyEngine::reportFiles(std::span<const BatchCopyOp> window, WindowFiles &files, const ItemStartFn &onItemStart, const ItemResultFn &onItemResult)
{
    const qsizetype count = qsizetype(files.size());
    for (qsizetype i = 0; i < count; ++i) {
        WindowFile &f = files[i];
        const BatchCopyOp &op = window[size_t(i)];
        int stopErr = 0;
        if (f.conflict && m_request.overwrite) {
            // copyOne() replaces the file at the name, or defers what it cannot replace.
            stopErr = copyOne(op, onItemStart, onItemResult);
        } else {
            onItemStart(op.index);
            if (f.conflict) {
                onItemResult(op.index, BatchItemResult::Conflict);
            } else if (f.err != 0) {
                discard(f);
                // As in copyOne(): a read error only concerns the source file.
                if (f.err == ECANCELED || (!f.readFailed && isFatalBatchCopyError(f.err))) {
                    if (f.err != ECANCELED) {
                        onItemResult(op.index, BatchItemResult::BatchFailed);
                    }
                    stopErr = f.err;
                } else {
                    onItemResult(op.index, BatchItemResult::Deferred);
                }
            } else {
                onItemResult(op.index, BatchItemResult::Copied);
            }
        }
        if (stopErr != 0) {
            for (qsizetype j = i + 1; j < count; ++j) {
                discard(files[j]);
            }
            return stopErr;
        }
    }
    return 0;
}

// NOTE: io_uring has no opcode for copy_file_range. UringCopyEngine moves the data of a file with
// reads and writes instead, so the whole file can go through the ring.
} // namespace

std::unique_ptr<BatchCopyEngine> makeUringCopyEngine(CopyRing *copyRing, PreserveFn preserve, gid_t egid, KilledFn isKilled, const CopyRequest &request)
{
    return std::make_unique<UringCopyEngine>(copyRing, std::move(preserve), egid, std::move(isKilled), request);
}
