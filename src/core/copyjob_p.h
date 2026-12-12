// -*- c++ -*-
/*
    This file is part of the KDE libraries
    SPDX-FileCopyrightText: 2026 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#pragma once

#include "kiocore_export.h"

#ifdef BUILD_TESTING

#include <KFileSystemType>

#include <chrono>
#include <optional>

namespace KIO
{

class TestPrivate
{
public:
    /*!
     * How long a running job waits between reports, 200ms by default. A test cannot wait that long
     * to see a job report more than once, and cannot make the job slower, so it shortens the wait.
     */
    KIOCORE_EXPORT static void setReportTimeout(std::chrono::milliseconds timeout);

    /*!
     * The number of batch copy commands that every CopyJob of the process has sent to a worker.
     */
    KIOCORE_EXPORT static int batchCopyCommandsSent();

    /*!
     * The number of batch trash commands that every CopyJob of the process has sent to a worker.
     */
    KIOCORE_EXPORT static int batchTrashCommandsSent();

    /*!
     * The number of files that every CopyJob of the process has copied with a file_copy job of
     * their own.
     */
    KIOCORE_EXPORT static int fileCopyJobsStarted();

    /*!
     * The filesystem type that CopyJob gives every local destination, or nothing for the real one.
     */
    KIOCORE_EXPORT static void setDestinationFileSystemType(std::optional<KFileSystemType::Type> type);
};
}
#endif
