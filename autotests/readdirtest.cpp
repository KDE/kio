/*
    SPDX-FileCopyrightText: 2026 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include "faultfsmount.h"
#include "kiotesthelper.h" // homeTmpDir

#include <kio/listjob.h>

#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTest>

#include <cerrno>

// The folders that these tests list are on faultfs, which reproduces what some filesystems return:
// names longer than the 256 bytes of d_name, as on CIFS, and no dot entries, as on some FUSE
// filesystems.
class ReadDirTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();
    void listsAFolderHoldingANameLongerThanDirent();
    void missingDotEntries_data();
    void missingDotEntries();

private:
    // A private folder of the mount, by its path through the mount.
    QString createFolder(const QString &name)
    {
        const QString served = m_mount.served() + name;
        if (!QDir().mkpath(served) || !QFile::setPermissions(served, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) {
            qWarning() << "Cannot create" << served;
        }
        return m_mount.mountPoint() + QLatin1Char('/') + name;
    }
    void createFile(const QString &folder, const QString &name)
    {
        QFile file(m_mount.served() + folder + QLatin1Char('/') + name);
        if (!file.open(QIODevice::WriteOnly)) {
            qWarning() << "Cannot create" << file.fileName();
        }
    }

    FaultFsMount m_mount;
    bool m_mounted = false;
};

void ReadDirTest::initTestCase()
{
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::instance()->setApplicationName(QStringLiteral("kio/readdirtest"));
    const QString root = homeTmpDir() + QStringLiteral("faultfs/");
    m_mounted = m_mount.mount(root + QStringLiteral("served"), root + QStringLiteral("mnt"));
}

void ReadDirTest::cleanupTestCase()
{
    m_mount.unmount();
    // Never delete through a mount that is still there.
    if (!m_mount.isMounted()) {
        QDir(homeTmpDir()).removeRecursively();
    }
}

void ReadDirTest::init()
{
    if (!m_mounted) {
        QSKIP(qPrintable(m_mount.skipReason()));
    }
}

void ReadDirTest::cleanup()
{
    QVERIFY(m_mount.setFaults({}));
    // faultfs serves the folder that it opened, so only its content goes.
    const QStringList names = QDir(m_mount.served()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QString &name : names) {
        QDir(m_mount.served() + name).removeRecursively();
    }
}

// The listing asks for the ACL, which builds the full path of every entry from its name.
void ReadDirTest::listsAFolderHoldingANameLongerThanDirent()
{
    const QString folder = createFolder(QStringLiteral("long"));
    createFile(QStringLiteral("long"), QStringLiteral("longname-marker"));
    createFile(QStringLiteral("long"), QStringLiteral("other-file"));
    // 173 two-byte Cyrillic letters, then one ASCII letter: 347 bytes.
    QByteArray longName;
    for (int i = 0; i < 173; ++i) {
        longName += "\xd0\xb0";
    }
    longName += 'x';
    QVERIFY(m_mount.setFaults("list_as longname-marker " + longName + '\n'));

    KIO::ListJob *job = KIO::listDir(QUrl::fromLocalFile(folder), KIO::HideProgressInfo);
    job->setUiDelegate(nullptr);
    job->setDetails(KIO::StatDefaultDetails | KIO::StatAcl);
    QStringList names;
    connect(job, &KIO::ListJob::entries, this, [&names](KIO::Job *, const KIO::UDSEntryList &entries) {
        for (const KIO::UDSEntry &entry : entries) {
            names.append(entry.stringValue(KIO::UDSEntry::UDS_NAME));
        }
    });

    QSignalSpy spy(job, &KJob::result);
    QVERIFY(spy.wait(10000));
    QCOMPARE(job->error(), 0);
    QVERIFY(names.contains(QStringLiteral("other-file")));
}

void ReadDirTest::missingDotEntries_data()
{
    QTest::addColumn<bool>("empty");
    QTest::addColumn<KIO::StatDetails>("details");
    QTest::addColumn<bool>("failDotStat");
    QTest::newRow("empty") << true << KIO::StatDetails(KIO::StatDefaultDetails) << false;
    QTest::newRow("non-empty") << false << KIO::StatDetails(KIO::StatDefaultDetails) << false;
    QTest::newRow("basic") << true << KIO::StatDetails(KIO::StatBasic) << false;
    QTest::newRow("stat-fails") << false << KIO::StatDetails(KIO::StatDefaultDetails) << true;
}

void ReadDirTest::missingDotEntries()
{
    QFETCH(bool, empty);
    QFETCH(KIO::StatDetails, details);
    QFETCH(bool, failDotStat);
    const QString folder = createFolder(QStringLiteral("dots"));
    if (!empty) {
        createFile(QStringLiteral("dots"), QStringLiteral("child"));
    }
    QByteArray faults = "no_dot_entries\n";
    if (failDotStat) {
        faults += "fail_stat_listed_dir dots " + QByteArray::number(EACCES) + '\n';
    }
    QVERIFY(m_mount.setFaults(faults));

    KIO::UDSEntryList roots;
    auto *job = KIO::listDir(QUrl::fromLocalFile(folder), KIO::HideProgressInfo);
    job->setUiDelegate(nullptr);
    job->setDetails(details);
    connect(job, &KIO::ListJob::entries, this, [&roots](KIO::Job *, const KIO::UDSEntryList &entries) {
        for (const auto &entry : entries) {
            if (entry.stringValue(KIO::UDSEntry::UDS_NAME) == QLatin1String(".")) {
                roots.append(entry);
            }
        }
    });

    QVERIFY2(job->exec(), qPrintable(job->errorString()));
    QCOMPARE(roots.size(), 1);
    QVERIFY(roots.constFirst().isDir());
    if (details == KIO::StatBasic || failDotStat) {
        QCOMPARE(roots.constFirst().count(), 2);
    } else {
        // The folder is private. The generic worker's default entry uses 0775.
        QCOMPARE(roots.constFirst().numberValue(KIO::UDSEntry::UDS_ACCESS), 0700);
    }
}

QTEST_GUILESS_MAIN(ReadDirTest)

#include "readdirtest.moc"
