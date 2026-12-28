/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2026 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#ifndef FAULTFSMOUNT_H
#define FAULTFSMOUNT_H

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTest>

#ifdef Q_OS_FREEBSD
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/ucred.h>
#endif

// Mounts faultfs, a FUSE filesystem that serves a folder and delays or fails the requests that its
// control file lists, see faultfs.cpp. Its mount counts as remote storage, as sshfs does.
// Link the test to the faultfsmount target.
class FaultFsMount
{
public:
    ~FaultFsMount()
    {
        unmount();
    }

    enum Caching {
        NoCache, // a test may change the served folder directly
        Cache, // everything goes through the mount, and the kernel keeps names and attributes
    };

    // Serves the folder at mountPoint, which must be an empty folder. On failure, skipReason() is set.
    bool mount(const QString &served, const QString &mountPoint, Caching caching = NoCache)
    {
        QDir().mkpath(served);
        QDir().mkpath(mountPoint);
        m_served = QFileInfo(served).canonicalFilePath() + QLatin1Char('/');
        m_mountPoint = QFileInfo(mountPoint).canonicalFilePath();
        m_control = m_served.chopped(1) + QStringLiteral(".faults");
        // A mount left by an earlier run that crashed.
        if (isMounted()) {
            forceUnmount();
        }
        if (!QFileInfo::exists(QStringLiteral("/dev/fuse"))) {
            m_skipReason = QStringLiteral("/dev/fuse is missing");
            return false;
        }
        if (!setFaults({})) {
            m_skipReason = QStringLiteral("Cannot write %1").arg(m_control);
            return false;
        }
        m_faultfs.setProcessChannelMode(QProcess::ForwardedChannels);
        QStringList arguments{m_served, m_control, m_mountPoint};
        if (caching == Cache) {
            arguments << QStringLiteral("cache");
        }
        m_faultfs.start(QStringLiteral(FAULTFS_EXECUTABLE), arguments);
        if (!m_faultfs.waitForStarted()) {
            m_skipReason = QStringLiteral("faultfs did not start");
            return false;
        }
        for (int i = 0; i < 100 && !isMounted() && m_faultfs.state() == QProcess::Running; ++i) {
            QTest::qWait(50);
        }
        if (!isMounted()) {
            m_skipReason = QStringLiteral("faultfs could not mount %1").arg(m_mountPoint);
            return false;
        }
        return true;
    }

    void unmount()
    {
#ifdef Q_OS_LINUX
        if (isMounted() && QProcess::execute(QStringLiteral("fusermount3"), {QStringLiteral("-u"), m_mountPoint}) != 0) {
            QProcess::execute(QStringLiteral("umount"), {m_mountPoint});
        }
#else
        if (isMounted()) {
            QProcess::execute(QStringLiteral("umount"), {m_mountPoint});
        }
#endif
        if (m_faultfs.state() != QProcess::NotRunning && !m_faultfs.waitForFinished(5000)) {
            m_faultfs.kill();
            m_faultfs.waitForFinished();
        }
    }

    bool isMounted() const
    {
        if (m_mountPoint.isEmpty()) {
            return false;
        }
#ifdef Q_OS_FREEBSD
        // MNT_NOWAIT: no statfs of a mount whose server may be gone.
        struct statfs *mounts = nullptr;
        const int count = getmntinfo(&mounts, MNT_NOWAIT);
        const QByteArray path = QFile::encodeName(m_mountPoint);
        for (int i = 0; i < count; ++i) {
            if (path == mounts[i].f_mntonname) {
                return true;
            }
        }
        return false;
#else
        QFile mountInfo(QStringLiteral("/proc/self/mountinfo"));
        if (!mountInfo.open(QIODevice::ReadOnly)) {
            return false;
        }
        const QByteArray field = ' ' + QFile::encodeName(m_mountPoint) + ' ';
        return mountInfo.readAll().contains(field);
#endif
    }

    // One fault a line, see faultfs.cpp. Read again each time a file is opened.
    bool setFaults(const QByteArray &faults)
    {
        QFile control(m_control);
        return control.open(QIODevice::WriteOnly | QIODevice::Truncate) && control.write(faults) == faults.size();
    }

    QString skipReason() const
    {
        return m_skipReason;
    }
    // The mount point, without a trailing slash.
    QString mountPoint() const
    {
        return m_mountPoint;
    }
    // The folder that faultfs serves, with a trailing slash: a test reads and writes there without
    // going through the mount. Remove only its content: faultfs keeps serving the folder it opened.
    QString served() const
    {
        return m_served;
    }

private:
    void forceUnmount()
    {
#ifdef Q_OS_LINUX
        QProcess::execute(QStringLiteral("fusermount3"), {QStringLiteral("-uz"), m_mountPoint});
#else
        QProcess::execute(QStringLiteral("umount"), {QStringLiteral("-f"), m_mountPoint});
#endif
    }

    QString m_served;
    QString m_mountPoint;
    QString m_control;
    QString m_skipReason;
    QProcess m_faultfs;
};

#endif
