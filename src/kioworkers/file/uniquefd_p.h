/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2026 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#ifndef UNIQUEFD_P_H
#define UNIQUEFD_P_H

#include <QtGlobal>

#include <cerrno>
#include <unistd.h>
#include <utility>

// A file descriptor that is closed with this object. The close keeps errno, so a caller can still
// read the failure that made it return.
class UniqueFd
{
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd)
        : m_fd(fd)
    {
    }
    UniqueFd(UniqueFd &&other) noexcept
        : m_fd(other.release())
    {
    }
    UniqueFd &operator=(UniqueFd &&other) noexcept
    {
        reset(other.release());
        return *this;
    }
    ~UniqueFd()
    {
        reset();
    }
    Q_DISABLE_COPY(UniqueFd)

    int get() const
    {
        return m_fd;
    }
    bool isValid() const
    {
        return m_fd >= 0;
    }
    // Gives up the descriptor without closing it.
    int release()
    {
        return std::exchange(m_fd, -1);
    }
    void reset(int fd = -1)
    {
        if (m_fd >= 0) {
            const int savedErrno = errno;
            ::close(m_fd);
            errno = savedErrno;
        }
        m_fd = fd;
    }

private:
    int m_fd = -1;
};

#endif // UNIQUEFD_P_H
