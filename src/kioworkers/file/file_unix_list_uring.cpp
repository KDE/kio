/*
    SPDX-FileCopyrightText: 2026 Chinmoy Pradhan <chinmoy.pradhan@machinesoul.in>

    SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#include "file_unix_list_uring_p.h"

#include "file.h"

#include <QByteArray>
#include <QDebug>

#include <liburing.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace
{
constexpr unsigned SubmissionEntries = 64;
constexpr unsigned CompletionEntries = 256;

// Open until the last call on it completes, so no call runs against a reused fd number.
struct Folder {
    int fd = -1;
    bool ended = false;
    ~Folder()
    {
        if (fd >= 0) {
            ::close(fd);
        }
    }
};

struct Request {
    quint64 tag = 0;
    std::shared_ptr<Folder> folder;
    QByteArray path;
    // Written on completion, possibly long after the folder ended.
    struct statx stx;
};
}

struct UringStatQueue::Private {
    struct io_uring ring;
    std::shared_ptr<Folder> folder;
    int inFlight = 0;
    int stranded = 0;
    std::unordered_set<Request *> requests;

    io_uring_sqe *nextSqe()
    {
        io_uring_sqe *sqe = io_uring_get_sqe(&ring);
        if (!sqe) {
            io_uring_submit(&ring);
            sqe = io_uring_get_sqe(&ring);
        }
        return sqe;
    }

    Request *queued(io_uring_sqe *sqe, std::unique_ptr<Request> request)
    {
        Request *req = request.release();
        io_uring_sqe_set_data(sqe, req);
        requests.insert(req);
        ++inFlight;
        return req;
    }
};

UringStatQueue::UringStatQueue()
    : d(new Private)
{
}

std::unique_ptr<UringStatQueue> UringStatQueue::create()
{
    if (qgetenv("KIO_LIST_URING") == "0") {
        return nullptr;
    }

    std::unique_ptr<UringStatQueue> queue(new UringStatQueue);
    // Older kernels refuse flags they don't know with EINVAL.
    const unsigned flagSets[] = {
#if defined(IORING_SETUP_SUBMIT_ALL) && defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_DEFER_TASKRUN)
        IORING_SETUP_CQSIZE | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN,
#endif
#if defined(IORING_SETUP_SUBMIT_ALL) && defined(IORING_SETUP_COOP_TASKRUN)
        IORING_SETUP_CQSIZE | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_COOP_TASKRUN,
#endif
        IORING_SETUP_CQSIZE,
    };
    int ret = -EINVAL;
    for (const unsigned flags : flagSets) {
        struct io_uring_params params;
        memset(&params, 0, sizeof(params));
        params.flags = flags;
        params.cq_entries = CompletionEntries;
        ret = io_uring_queue_init_params(SubmissionEntries, &queue->d->ring, &params);
        if (ret != -EINVAL) {
            break;
        }
    }
    if (ret < 0) {
        // e.g. kernel.io_uring_disabled, or a seccomp filter in a container
        qCDebug(KIO_FILE) << "Listing without io_uring:" << strerror(-ret);
        queue->d.reset();
        return nullptr;
    }
    // Before Linux 5.11, liburing waits with timeout requests of its own, whose completions would
    // be mistaken for ours.
    if (!(queue->d->ring.features & IORING_FEAT_EXT_ARG)) {
        qCDebug(KIO_FILE) << "Listing without io_uring: the kernel is too old";
        return nullptr;
    }

    // A call stuck on a dead mount keeps its kernel thread, so allow more than the CPU-based default.
    unsigned int maxWorkers[2] = {SubmissionEntries + 32, 0};
    io_uring_register_iowq_max_workers(&queue->d->ring, maxWorkers);

    io_uring_probe *probe = io_uring_get_probe_ring(&queue->d->ring);
    const bool canStatx = probe && io_uring_opcode_supported(probe, IORING_OP_STATX);
    if (probe) {
        io_uring_free_probe(probe);
    }
    if (!canStatx) {
        qCDebug(KIO_FILE) << "Listing without io_uring: the kernel has no statx for it";
        return nullptr;
    }
    return queue;
}

UringStatQueue::~UringStatQueue()
{
    if (!d) {
        return;
    }
    endFolder();
    // The kernel does not let this thread exit while its calls are in flight, and the thread is
    // joined from the application's thread once it has finished. Wait for them here instead, so
    // that a call stuck on a dead mount holds back this thread only, as a blocking stat would.
    if (!d->requests.empty()) {
        qCDebug(KIO_FILE) << "Waiting for" << d->requests.size() << "calls of the listing queue still in flight";
    }
    while (!d->requests.empty() && wait(std::chrono::seconds(1), [](const Completion &) { })) { }
    if (!d->requests.empty()) {
        // io_uring failed. The kernel still writes to these when their calls complete, so leak them.
        d->requests.clear();
    }
    io_uring_queue_exit(&d->ring);
}

bool UringStatQueue::beginFolder(int dirFd)
{
    endFolder();
    const int fd = fcntl(dirFd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }
    d->folder = std::make_shared<Folder>();
    d->folder->fd = fd;
    return true;
}

void UringStatQueue::endFolder()
{
    if (!d->folder) {
        return;
    }
    d->folder->ended = true;
    d->stranded += d->inFlight;
    d->inFlight = 0;
    d->folder.reset();
}

bool UringStatQueue::statx(quint64 tag, const char *name, int flags, unsigned int mask)
{
    if (!d->folder) {
        return false;
    }
    io_uring_sqe *sqe = d->nextSqe();
    if (!sqe) {
        return false;
    }
    auto request = std::make_unique<Request>();
    request->tag = tag;
    request->folder = d->folder;
    request->path = name;
    io_uring_prep_statx(sqe, d->folder->fd, request->path.constData(), flags, mask, &request->stx);
    d->queued(sqe, std::move(request));
    return true;
}

bool UringStatQueue::wait(std::chrono::milliseconds timeout, const std::function<void(const Completion &)> &onCompletion)
{
    struct __kernel_timespec ts;
    ts.tv_sec = timeout.count() / 1000;
    ts.tv_nsec = (timeout.count() % 1000) * 1000000;
    io_uring_cqe *cqe = nullptr;
    const int ret = io_uring_submit_and_wait_timeout(&d->ring, &cqe, 1, &ts, nullptr);
    if (ret < 0 && ret != -ETIME && ret != -EINTR) {
        qCWarning(KIO_FILE) << "The listing queue failed:" << strerror(-ret);
        endFolder();
        return false;
    }

    // Callbacks queue more calls, so take the completions off the ring first.
    std::vector<std::pair<Request *, int>> completed;
    unsigned head;
    io_uring_for_each_cqe(&d->ring, head, cqe)
    {
        completed.emplace_back(static_cast<Request *>(io_uring_cqe_get_data(cqe)), cqe->res);
    }
    io_uring_cq_advance(&d->ring, unsigned(completed.size()));

    for (const auto &[req, result] : completed) {
        d->requests.erase(req);
        const std::unique_ptr<Request> owned(req);
        if (req->folder->ended) {
            --d->stranded;
            continue;
        }
        --d->inFlight;
        onCompletion(Completion{req->tag, result, &req->stx});
    }
    return true;
}

int UringStatQueue::inFlight() const
{
    return d->inFlight;
}

int UringStatQueue::stranded() const
{
    return d->stranded;
}
