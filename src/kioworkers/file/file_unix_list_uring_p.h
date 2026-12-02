/*
    SPDX-FileCopyrightText: 2026 Chinmoy Pradhan <chinmoy.pradhan@machinesoul.in>

    SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#ifndef FILE_UNIX_LIST_URING_P_H
#define FILE_UNIX_LIST_URING_P_H

#include <QtGlobal>

#include <chrono>
#include <functional>
#include <memory>

#include <sys/stat.h>

// Keeps the stat calls of a listing in flight together through io_uring, so an entry on a
// filesystem that does not answer holds back only itself.
class UringStatQueue
{
public:
    struct Completion {
        quint64 tag;
        int result; // as the syscall returns it, or -errno
        const struct statx *stx; // valid during the callback only
    };

    // Null if io_uring is unusable or KIO_LIST_URING=0 is set.
    static std::unique_ptr<UringStatQueue> create();
    ~UringStatQueue();

    UringStatQueue(const UringStatQueue &) = delete;
    UringStatQueue &operator=(const UringStatQueue &) = delete;

    // Names passed to statx() are relative to dirFd. Calls of an ended folder that are still in
    // flight complete without being reported.
    bool beginFolder(int dirFd);
    void endFolder();

    // False if the call could not be queued.
    bool statx(quint64 tag, const char *name, int flags, unsigned int mask);

    // Returns false if io_uring failed, which ends the folder.
    bool wait(std::chrono::milliseconds timeout, const std::function<void(const Completion &)> &onCompletion);

    int inFlight() const;
    // Calls of ended folders that have not completed yet, each holding a kernel thread.
    int stranded() const;

private:
    UringStatQueue();
    struct Private;
    std::unique_ptr<Private> d;
};

#endif
