/*
    SPDX-FileCopyrightText: 2026 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include <kio/listjob.h>

#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>

// A CIFS mount can return file names longer than the 256 bytes of d_name, which no local
// filesystem accepts. While s_fakeLongName is set, the entry called longname-marker comes back
// from readdir() with a name of 347 bytes. The test executable exports readdir() and readdir64(),
// so they take the place of the C library ones for the file worker, which runs in this process.
static std::atomic_bool s_fakeLongName = false;

template<typename Entry>
static Entry *withLongName(Entry *entry)
{
    alignas(Entry) static char buffer[sizeof(Entry) + 512];
    if (!entry || !s_fakeLongName || std::strcmp(entry->d_name, "longname-marker") != 0) {
        return entry;
    }
    auto *fake = reinterpret_cast<Entry *>(buffer);
    std::memcpy(fake, entry, offsetof(Entry, d_name));
    // 173 two-byte Cyrillic letters, then one ASCII letter.
    char *name = fake->d_name;
    for (int i = 0; i < 173; ++i) {
        name[2 * i] = char(0xd0);
        name[2 * i + 1] = char(0xb0);
    }
    name[346] = 'x';
    name[347] = '\0';
    return fake;
}

// Some FUSE filesystems omit both dot entries, even in an empty directory.
static std::atomic_bool s_omitDotEntries = false;

template<typename Entry>
static Entry *readEntry(DIR *dir, Entry *(*read)(DIR *))
{
    Entry *entry = read(dir);
    if (s_omitDotEntries) {
        while (entry && (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)) {
            entry = read(dir);
        }
    }
    return withLongName(entry);
}

// While set, the stat of "." through a directory descriptor fails, as it can on a FUSE mount.
static std::atomic_bool s_failDotStat = false;

extern "C" Q_DECL_EXPORT int statx(int dirfd, const char *path, int flags, unsigned int mask, struct statx *buf)
{
    static auto real = reinterpret_cast<int (*)(int, const char *, int, unsigned int, struct statx *)>(dlsym(RTLD_NEXT, "statx"));
    if (s_failDotStat && dirfd != AT_FDCWD && std::strcmp(path, ".") == 0) {
        errno = EACCES;
        return -1;
    }
    return real(dirfd, path, flags, mask, buf);
}

extern "C" Q_DECL_EXPORT struct dirent *readdir(DIR *dir)
{
    static auto real = reinterpret_cast<struct dirent *(*)(DIR *)>(dlsym(RTLD_NEXT, "readdir"));
    return readEntry(dir, real);
}

#ifdef __GLIBC__
extern "C" Q_DECL_EXPORT struct dirent64 *readdir64(DIR *dir)
{
    static auto real = reinterpret_cast<struct dirent64 *(*)(DIR *)>(dlsym(RTLD_NEXT, "readdir64"));
    return readEntry(dir, real);
}
#endif

class ReadDirTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void listsAFolderHoldingANameLongerThanDirent();
    void missingDotEntries_data();
    void missingDotEntries();
};

// The listing asks for the ACL, which builds the full path of every entry from its name.
void ReadDirTest::listsAFolderHoldingANameLongerThanDirent()
{
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    QFile marker(tempDir.filePath(QStringLiteral("longname-marker")));
    QVERIFY(marker.open(QIODevice::WriteOnly));
    marker.close();
    QFile other(tempDir.filePath(QStringLiteral("other-file")));
    QVERIFY(other.open(QIODevice::WriteOnly));
    other.close();

    KIO::ListJob *job = KIO::listDir(QUrl::fromLocalFile(tempDir.path()), KIO::HideProgressInfo);
    job->setUiDelegate(nullptr);
    job->setDetails(KIO::StatDefaultDetails | KIO::StatAcl);
    QStringList names;
    connect(job, &KIO::ListJob::entries, this, [&names](KIO::Job *, const KIO::UDSEntryList &entries) {
        for (const KIO::UDSEntry &entry : entries) {
            names.append(entry.stringValue(KIO::UDSEntry::UDS_NAME));
        }
    });

    s_fakeLongName = true;
    QSignalSpy spy(job, &KJob::result);
    const bool finished = spy.wait(10000);
    s_fakeLongName = false;

    QVERIFY(finished);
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
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    if (!empty) {
        QFile file(dir.filePath(QStringLiteral("child")));
        QVERIFY(file.open(QIODevice::WriteOnly));
    }

    KIO::UDSEntryList roots;
    auto *job = KIO::listDir(QUrl::fromLocalFile(dir.path()), KIO::HideProgressInfo);
    job->setUiDelegate(nullptr);
    job->setDetails(details);
    connect(job, &KIO::ListJob::entries, this, [&roots](KIO::Job *, const KIO::UDSEntryList &entries) {
        for (const auto &entry : entries) {
            if (entry.stringValue(KIO::UDSEntry::UDS_NAME) == QLatin1String(".")) {
                roots.append(entry);
            }
        }
    });

    s_omitDotEntries = true;
    s_failDotStat = failDotStat;
    const bool success = job->exec();
    s_failDotStat = false;
    s_omitDotEntries = false;

    QVERIFY(success);
    QCOMPARE(roots.size(), 1);
    QVERIFY(roots.constFirst().isDir());
    if (details == KIO::StatBasic || failDotStat) {
        QCOMPARE(roots.constFirst().count(), 2);
    } else {
        // QTemporaryDir is private. The generic worker's default entry uses 0775.
        QCOMPARE(roots.constFirst().numberValue(KIO::UDSEntry::UDS_ACCESS), 0700);
    }
}

QTEST_GUILESS_MAIN(ReadDirTest)

#include "readdirtest.moc"
