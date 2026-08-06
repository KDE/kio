/*
    This file is part of the KDE libraries
    SPDX-FileCopyrightText: 2026 Meven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include "filepreviewjobtest.h"

#include "../src/gui/filepreviewjob.h"
#include "../src/gui/previewjob.h"
#include "../src/gui/standardthumbnailjob_p.h"
#include "../src/gui/thumbnailcache_p.h"
#include "worker_p.h" // KIO::Worker::setTestWorkerFactory
#include "workerbase.h"
#include "workerfactory.h"

#include <KFileItem>
#include <KIO/UDSEntry>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSize>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTest>
#include <QThread>
#include <QTimer>

#include <sys/stat.h>
#ifndef Q_OS_WIN
#include <unistd.h>
#endif

QTEST_GUILESS_MAIN(FilePreviewJobTest)

using namespace KIO;

// A cached-thumbnail stand-in: cachedW x cachedH px with the metadata isCacheValid()
// reads. origW/origH <= 0 omit the original-size tags.
static QImage makeCachedThumb(int cachedW, int cachedH, const QByteArray &origName, qint64 mtime, int origW, int origH)
{
    QImage thumb(cachedW, cachedH, QImage::Format_ARGB32);
    thumb.fill(Qt::black);
    thumb.setText(QStringLiteral("Thumb::URI"), QString::fromUtf8(origName));
    thumb.setText(QStringLiteral("Thumb::MTime"), QString::number(mtime));
    if (origW > 0) {
        thumb.setText(QStringLiteral("Thumb::Image::Width"), QString::number(origW));
    }
    if (origH > 0) {
        thumb.setText(QStringLiteral("Thumb::Image::Height"), QString::number(origH));
    }
    return thumb;
}

namespace
{
class PreviewJobWithAccess : public KIO::PreviewJob
{
public:
    using KIO::PreviewJob::PreviewJob;
    const QList<KJob *> &jobs() const
    {
        return subjobs();
    }
};

// A remote file, kio-test://host/<name>, that a preview has to download first.
// "fails.mp4" sends 8 KiB, then the transfer breaks. "slow.mp4" sends 8 KiB every 20 ms until the
// transfer is killed, or for 1 s.
class DownloadWorker : public KIO::WorkerBase
{
public:
    DownloadWorker(const QByteArray &pool, const QByteArray &app)
        : WorkerBase(QByteArrayLiteral("kio-test"), pool, app)
    {
    }

    KIO::WorkerResult stat(const QUrl &url) override
    {
        KIO::UDSEntry entry;
        entry.fastInsert(KIO::UDSEntry::UDS_NAME, url.fileName());
        entry.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, S_IFREG);
        entry.fastInsert(KIO::UDSEntry::UDS_SIZE, 8192 * 50);
        statEntry(entry);
        return KIO::WorkerResult::pass();
    }

    KIO::WorkerResult get(const QUrl &url) override
    {
        mimeType(QStringLiteral("video/mp4"));
        const QByteArray chunk(8192, 'x');
        data(chunk);
        if (url.fileName() == QLatin1String("fails.mp4")) {
            return KIO::WorkerResult::fail(KIO::ERR_CONNECTION_BROKEN, url.toDisplayString());
        }
        for (int i = 0; i < 50 && !wasKilled(); ++i) {
            QThread::msleep(20);
            data(chunk);
        }
        data(QByteArray());
        return KIO::WorkerResult::pass();
    }
};

class DownloadWorkerFactory : public KIO::WorkerFactory
{
public:
    using KIO::WorkerFactory::WorkerFactory;
    std::unique_ptr<KIO::WorkerBase> createWorker(const QByteArray &pool, const QByteArray &app) override
    {
        return std::make_unique<DownloadWorker>(pool, app);
    }
};

QString localCopiesRoot()
{
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/kpreviewjob/");
}

QString localCopiesOfThisProcess()
{
    return localCopiesRoot() + QString::number(QCoreApplication::applicationPid());
}

// A preview job of a remote file, which has to download the file first
std::unique_ptr<FilePreviewJob> previewOfRemoteFile(const QString &fileName)
{
    const KFileItem item(QUrl(QStringLiteral("kio-test://host/") + fileName));
    PreviewOptions options;
    options.size = QSize(128, 128);
    auto job = std::make_unique<FilePreviewJob>(item, FilePreviewJob::UnknownDeviceId, options, PreviewSetupData());
    job->setAutoDelete(false);
    return job;
}
} // namespace

void FilePreviewJobTest::initTestCase()
{
    QStandardPaths::setTestModeEnabled(true);
    // The worker keeps only a weak pointer to its factory.
    static const auto factory = std::make_shared<DownloadWorkerFactory>();
    KIO::Worker::setTestWorkerFactory(factory);
}

void FilePreviewJobTest::testTimeoutTimerStoppedOnFinish()
{
    // Regression test: FilePreviewJob's timeout timer used to keep running after
    // the job had finished. If the job's deferred deletion was stalled behind a
    // nested event loop (e.g. an open context menu via QMenu::exec), the timer
    // would later fire on the already-finished job and crash in KJob::kill().

    QTemporaryDir thumbRoot;
    QVERIFY(thumbRoot.isValid());

    QTemporaryFile file;
    QVERIFY(file.open());
    file.write("test");
    file.close();

    const KFileItem item(QUrl::fromLocalFile(file.fileName()));

    PreviewOptions options;
    options.size = QSize(128, 128);

    PreviewSetupData setupData;
    setupData.thumbRoot = thumbRoot.path();
    // Leave pluginByMimeTable empty on purpose: with no thumbnailer plugin the
    // job finishes quickly, which is all we need to exercise the start()->finish
    // lifecycle of the timeout timer (no thumbnail worker required).

    auto *job = new FilePreviewJob(item, FilePreviewJob::UnknownDeviceId, options, setupData);
    job->setAutoDelete(false);

    QSignalSpy resultSpy(job, &KJob::result);
    job->start();

    QVERIFY(resultSpy.wait());
    QCOMPARE(resultSpy.count(), 1);

    // The job finished well within the 5s timeout interval, so the only reason
    // the single-shot timer can be inactive is that finishing stopped it.
    QVERIFY(job->m_timeoutTimer);
    QVERIFY(!job->m_timeoutTimer->isActive());

    // It must also not fire afterwards: spinning the event loop must not produce
    // a second result (the old code re-entered emitResult() via slotTimeout()).
    QTest::qWait(50);
    QCOMPARE(resultSpy.count(), 1);

    delete job;
}

void FilePreviewJobTest::testKilledPreviewJobCleansUpHelperSubjobs()
{
    QTemporaryFile file;
    QVERIFY(file.open());
    file.write("test");
    file.close();

    const KFileItem item(QUrl::fromLocalFile(file.fileName()));
    const KFileItemList items{item};

    auto job = std::make_unique<PreviewJobWithAccess>(items, QSize(128, 128));
    job->setAutoDelete(false);

    // The helper is a child, not a subjob, and too short-lived for QTRY_VERIFY to catch.
    QPointer<KIO::Job> helperJob;
    QVERIFY(QTest::qWaitFor(
        [&]() {
            helperJob = job->findChild<KIO::Job *>(QString(), Qt::FindDirectChildrenOnly);
            return !helperJob.isNull();
        },
        10000));
    QVERIFY(job->jobs().isEmpty());
    QSignalSpy helperFinished(helperJob.data(), &KJob::finished);

    QVERIFY(job->kill());

    QCOMPARE(helperFinished.size(), 1);
    QTRY_VERIFY(helperJob.isNull());
    QVERIFY(job->jobs().isEmpty());
}

void FilePreviewJobTest::testCacheSizeValidation_data()
{
    QTest::addColumn<int>("cachedW");
    QTest::addColumn<int>("cachedH");
    QTest::addColumn<int>("origW");
    QTest::addColumn<int>("origH");
    QTest::addColumn<bool>("expectedValid");
    QTest::addColumn<QSize>("expectedOutputSize"); // emitted preview when the cache is accepted

    // The request below needs 256 * 1.75 == 448 px (longer edge).
    QTest::newRow("exact size") << 448 << 448 << 4000 << 3000 << true << QSize(448, 448);
    QTest::newRow("larger than needed") << 512 << 512 << 4000 << 3000 << true << QSize(448, 448); // downscaled
    // Too small for the current request, but the original is large enough to yield a
    // bigger thumbnail: reject so it is regenerated at full resolution.
    QTest::newRow("too small, large original") << 256 << 256 << 4000 << 3000 << false << QSize();
    // Too small, but the original is itself that small: keep it, regenerating would
    // not produce anything bigger and would just repeat on every request.
    QTest::newRow("too small, small original") << 256 << 200 << 256 << 200 << true << QSize(256, 200);
    // Too small, but no original-size metadata to prove a bigger one exists: keep it.
    QTest::newRow("too small, no metadata") << 256 << 256 << 0 << 0 << true << QSize(256, 256);
}

void FilePreviewJobTest::testCacheSizeValidation()
{
    QFETCH(int, cachedW);
    QFETCH(int, cachedH);
    QFETCH(int, origW);
    QFETCH(int, origH);
    QFETCH(bool, expectedValid);
    QFETCH(QSize, expectedOutputSize);

    QTemporaryDir thumbRoot;
    QVERIFY(thumbRoot.isValid());

    const KFileItem item(QUrl::fromLocalFile(QStringLiteral("/tmp/does-not-matter.png")));

    PreviewOptions options;
    options.size = QSize(256, 256);
    options.devicePixelRatio = 1.75; // needed longer edge = 256 * 1.75 = 448 px

    PreviewSetupData setupData;
    setupData.thumbRoot = thumbRoot.path();

    auto *job = new FilePreviewJob(item, FilePreviewJob::UnknownDeviceId, options, setupData);
    job->setAutoDelete(false);

    // Make isCacheValid()'s identity checks pass (matching URI and mtime, no
    // Thumb::Size and no thumbnailer plugin), so only the size logic is exercised.
    const QByteArray origName = "file:///tmp/does-not-matter.png";
    const qint64 mtime = 1000000;
    job->m_origName = origName;
    job->m_tOrig = QDateTime::fromSecsSinceEpoch(mtime);

    QImage thumb = makeCachedThumb(cachedW, cachedH, origName, mtime, origW, origH);
    thumb.setDevicePixelRatio(options.devicePixelRatio); // as loadThumbnailFromCache() sets it
    QCOMPARE(job->isCacheValid(thumb), expectedValid);

    if (expectedValid) {
        // An accepted cache is emitted as-is (only downscaled when larger than needed).
        job->emitPreview(thumb);
        QCOMPARE(job->previewImage().size(), expectedOutputSize);
    }

    delete job;
}

void FilePreviewJobTest::testGeneratedImageDevicePixelRatio_data()
{
    QTest::addColumn<qreal>("dpr");
    QTest::addColumn<QSize>("thumbSize"); // source thumbnail, in device pixels
    QTest::addColumn<QSize>("requestSize"); // PreviewOptions::size, in logical pixels
    QTest::addColumn<QSize>("expectedSize"); // emitted image, in device pixels

    // Source larger than requestSize * dpr, so emitPreview() scales it down to that.
    QTest::newRow("scaled down, 1.75x") << 1.75 << QSize(448, 448) << QSize(128, 128) << QSize(224, 224);
    QTest::newRow("scaled down, 2x") << 2.0 << QSize(512, 512) << QSize(128, 128) << QSize(256, 256);
    // Source already fits within requestSize * dpr, so it is passed through unscaled.
    QTest::newRow("not scaled, 1.75x") << 1.75 << QSize(100, 100) << QSize(256, 256) << QSize(100, 100);
}

void FilePreviewJobTest::testGeneratedImageDevicePixelRatio()
{
    QFETCH(qreal, dpr);
    QFETCH(QSize, thumbSize);
    QFETCH(QSize, requestSize);
    QFETCH(QSize, expectedSize);

    QTemporaryDir thumbRoot;
    QVERIFY(thumbRoot.isValid());

    const KFileItem item(QUrl::fromLocalFile(QStringLiteral("/tmp/does-not-matter.png")));

    PreviewOptions options;
    options.size = requestSize;
    options.devicePixelRatio = dpr;

    PreviewSetupData setupData;
    setupData.thumbRoot = thumbRoot.path();

    auto *job = new FilePreviewJob(item, FilePreviewJob::UnknownDeviceId, options, setupData);
    job->setAutoDelete(false);

    QImage thumb(thumbSize, QImage::Format_ARGB32);
    thumb.fill(Qt::black);
    thumb.setDevicePixelRatio(dpr);

    // emitPreview() produces the image delivered by PreviewJob::generated(); it must
    // carry the device pixel ratio and be scaled to the requested device-pixel size.
    job->emitPreview(thumb);
    QCOMPARE(job->previewImage().devicePixelRatio(), dpr);
    QCOMPARE(job->previewImage().size(), expectedSize);

    delete job;
}

void FilePreviewJobTest::testSupportedDevicePixelRatio_data()
{
    QTest::addColumn<QSize>("imageSize");
    QTest::addColumn<qreal>("expectedDpr");

    // Shown at logical size 128 with a max ratio of 1.75, so the full-resolution target is
    // 224 px. The claimed ratio must be what the image resolution supports, floored at 1
    // and capped at 1.75.
    QTest::newRow("sufficient") << QSize(224, 224) << qreal(1.75);
    QTest::newRow("more than max") << QSize(300, 300) << qreal(1.75);
    QTest::newRow("insufficient") << QSize(150, 150) << (qreal(150) / 128);
    QTest::newRow("below 1x") << QSize(100, 100) << qreal(1.0);
    QTest::newRow("non-square uses longer edge") << QSize(224, 90) << qreal(1.75);
}

void FilePreviewJobTest::testSupportedDevicePixelRatio()
{
    QFETCH(QSize, imageSize);
    QFETCH(qreal, expectedDpr);

    QCOMPARE(KIO::supportedDevicePixelRatio(imageSize, QSize(128, 128), 1.75), expectedDpr);
}

namespace
{
// Creates a regular file with some content and returns a KFileItem carrying its modification time
// and size, as an item from a directory listing does. The cached thumbnail of a file is told from
// an outdated one by those two, so an item without them can answer nothing.
KFileItem makeFileItem(const QString &path)
{
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write("some content");
        file.close();
    }

    const QFileInfo info(path);
    KIO::UDSEntry entry;
    entry.reserve(4);
    entry.fastInsert(KIO::UDSEntry::UDS_NAME, info.fileName());
    entry.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, S_IFREG);
    entry.fastInsert(KIO::UDSEntry::UDS_SIZE, info.size());
    entry.fastInsert(KIO::UDSEntry::UDS_MODIFICATION_TIME, info.lastModified().toSecsSinceEpoch());
    return KFileItem(entry, QUrl::fromLocalFile(path));
}

// The key the cache is written and read under: the url of the file the item stands for.
QByteArray cacheUri(const KFileItem &item)
{
    return item.targetUrl().toEncoded(QUrl::RemovePassword | QUrl::FullyEncoded);
}

// What the cache holds for an item, read the way the lookups of a job read it.
QImage cachedThumbnailFor(const KFileItem &item, const QSize &size, qreal devicePixelRatio = 1.0)
{
    return ThumbnailCache::thumbnailFor(cacheUri(item),
                                        ThumbnailCache::rootPath(),
                                        size,
                                        devicePixelRatio,
                                        item.time(KFileItem::ModificationTime).toSecsSinceEpoch(),
                                        item.size());
}

// Writes a thumbnail into the cache for the given source url at size and ratio, stamped with the
// freedesktop metadata a thumbnailer writes.
void writeCachedThumbnail(const QUrl &url, const QSize &size, qreal dpr, qint64 mtimeSecs, qint64 fileSize)
{
    const QByteArray uri = url.toEncoded(QUrl::RemovePassword | QUrl::FullyEncoded);
    const QString path = ThumbnailCache::filePath(uri, ThumbnailCache::rootPath(), size, dpr);
    QDir().mkpath(QFileInfo(path).absolutePath());

    QImage thumb(64, 64, QImage::Format_ARGB32);
    thumb.fill(Qt::blue);
    thumb.setText(QStringLiteral("Thumb::URI"), QString::fromUtf8(uri));
    thumb.setText(QStringLiteral("Thumb::MTime"), QString::number(mtimeSecs));
    thumb.setText(QStringLiteral("Thumb::Size"), QString::number(fileSize));
    thumb.save(path, "png");
}
}

void FilePreviewJobTest::testCachedPreviewReturnsFreshThumbnail()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const KFileItem item = makeFileItem(dir.filePath(QStringLiteral("photo.png")));
    const QSize size(256, 256);

    writeCachedThumbnail(item.targetUrl(), size, 1.0, item.time(KFileItem::ModificationTime).toSecsSinceEpoch(), item.size());

    QVERIFY(!cachedThumbnailFor(item, size).isNull());
}

// A thumbnail made from an older state of the file is not served: a caller reading the cache has no
// way of telling that it still has to be made again, so it is left to the job which makes previews.
void FilePreviewJobTest::testCachedPreviewServesAStaleThumbnail()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const KFileItem item = makeFileItem(dir.filePath(QStringLiteral("photo.png")));
    const QSize size(256, 256);

    writeCachedThumbnail(item.targetUrl(), size, 1.0, item.time(KFileItem::ModificationTime).toSecsSinceEpoch() - 60, item.size());

    QVERIFY(cachedThumbnailFor(item, size).isNull());
}

void FilePreviewJobTest::testCachedPreviewMissReturnsNull()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const KFileItem item = makeFileItem(dir.filePath(QStringLiteral("photo.png")));

    QVERIFY(cachedThumbnailFor(item, QSize(256, 256)).isNull());
}

// A folder and a remote file have nothing in the cache to read.
void FilePreviewJobTest::testCachedPreviewRejectsIneligibleItems()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QSize size(256, 256);

    const KFileItem dirItem(QUrl::fromLocalFile(dir.path()));
    QVERIFY(cachedThumbnailFor(dirItem, size).isNull());

    const KFileItem remoteItem(QUrl(QStringLiteral("ftp://example.com/photo.png")));
    QVERIFY(cachedThumbnailFor(remoteItem, size).isNull());
}

// The directory a thumbnail is looked for in has to be the one it is written to. What is written
// is generated at the cache size of the request times the ratio of the screen, so that product is
// what names the directory, and a size that no directory takes is not cached at all.
void FilePreviewJobTest::testCacheDirMatchesWhatIsWritten_data()
{
    QTest::addColumn<QSize>("size");
    QTest::addColumn<qreal>("devicePixelRatio");
    QTest::addColumn<QString>("expectedDir");

    QTest::newRow("64 at 1") << QSize(64, 64) << 1.0 << QStringLiteral("normal/");
    QTest::newRow("64 at 1.25") << QSize(64, 64) << 1.25 << QStringLiteral("large/");
    QTest::newRow("64 at 1.5") << QSize(64, 64) << 1.5 << QStringLiteral("large/");
    QTest::newRow("64 at 2") << QSize(64, 64) << 2.0 << QStringLiteral("large/");
    QTest::newRow("64 at 3") << QSize(64, 64) << 3.0 << QStringLiteral("x-large/");
    QTest::newRow("128 at 1") << QSize(128, 128) << 1.0 << QStringLiteral("normal/");
    QTest::newRow("128 at 2") << QSize(128, 128) << 2.0 << QStringLiteral("large/");
    QTest::newRow("129 at 1") << QSize(129, 129) << 1.0 << QStringLiteral("large/");
    QTest::newRow("129 at 1.25") << QSize(129, 129) << 1.25 << QStringLiteral("x-large/");
    QTest::newRow("160 at 2.5") << QSize(160, 160) << 2.5 << QStringLiteral("xx-large/");
    QTest::newRow("256 at 4") << QSize(256, 256) << 4.0 << QStringLiteral("xx-large/");
    QTest::newRow("512 at 4") << QSize(512, 512) << 4.0 << QString();
    QTest::newRow("600 at 2") << QSize(600, 600) << 2.0 << QString();
}

void FilePreviewJobTest::testCacheDirMatchesWhatIsWritten()
{
    QFETCH(QSize, size);
    QFETCH(qreal, devicePixelRatio);
    QFETCH(QString, expectedDir);

    QCOMPARE(ThumbnailCache::tierDir(ThumbnailCache::cacheSize(size), devicePixelRatio), expectedDir);

    const QString path = ThumbnailCache::filePath(QByteArrayLiteral("file:///a"), QStringLiteral("/thumbs/"), size, devicePixelRatio);
    if (expectedDir.isEmpty()) {
        QVERIFY(path.isEmpty());
    } else {
        QVERIFY(path.startsWith(QStringLiteral("/thumbs/") + expectedDir));
    }
}

// A thumbnail cached for a screen of a given ratio is found again by a request of that ratio.
void FilePreviewJobTest::testCachedPreviewFoundAtDevicePixelRatio_data()
{
    QTest::addColumn<QSize>("size");
    QTest::addColumn<qreal>("devicePixelRatio");

    QTest::newRow("64 at 1") << QSize(64, 64) << 1.0;
    QTest::newRow("64 at 1.5") << QSize(64, 64) << 1.5;
    QTest::newRow("64 at 2") << QSize(64, 64) << 2.0;
    QTest::newRow("128 at 2") << QSize(128, 128) << 2.0;
    QTest::newRow("200 at 1.25") << QSize(200, 200) << 1.25;
    QTest::newRow("256 at 2") << QSize(256, 256) << 2.0;
}

void FilePreviewJobTest::testCachedPreviewFoundAtDevicePixelRatio()
{
    QFETCH(QSize, size);
    QFETCH(qreal, devicePixelRatio);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const KFileItem item = makeFileItem(dir.filePath(QStringLiteral("photo.png")));

    writeCachedThumbnail(item.targetUrl(), size, devicePixelRatio, item.time(KFileItem::ModificationTime).toSecsSinceEpoch(), item.size());

    QVERIFY(!cachedThumbnailFor(item, size, devicePixelRatio).isNull());
}

// A thumbnail too large for any of the cache directories has none to go in, so it is made for the
// request alone: no directory is named for it, and nothing is read from the root of the cache,
// where such a thumbnail used to be written.
void FilePreviewJobTest::testNoCacheBucketLeavesTheCacheAlone()
{
    const QSize size(512, 512);
    const qreal devicePixelRatio = 4.0;

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const KFileItem item = makeFileItem(dir.filePath(QStringLiteral("photo.png")));
    const QByteArray uri = cacheUri(item);
    const QString thumbRoot = ThumbnailCache::rootPath();

    QVERIFY(ThumbnailCache::tierDir(ThumbnailCache::cacheSize(size), devicePixelRatio).isEmpty());
    QVERIFY(ThumbnailCache::filePath(uri, thumbRoot, size, devicePixelRatio).isEmpty());

    QCryptographicHash md5(QCryptographicHash::Md5);
    md5.addData(uri);
    const QString strayPath = thumbRoot + QString::fromLatin1(md5.result().toHex()) + QLatin1String(".png");
    QDir().mkpath(thumbRoot);
    QImage stray(64, 64, QImage::Format_ARGB32);
    stray.fill(Qt::red);
    stray.setText(QStringLiteral("Thumb::URI"), QString::fromUtf8(uri));
    stray.setText(QStringLiteral("Thumb::MTime"), QString::number(item.time(KFileItem::ModificationTime).toSecsSinceEpoch()));
    stray.setText(QStringLiteral("Thumb::Size"), QString::number(item.size()));
    QVERIFY(stray.save(strayPath, "png"));

    QVERIFY(cachedThumbnailFor(item, size, devicePixelRatio).isNull());

    QVERIFY(QFile::remove(strayPath));
}

/**
 * An item whose cached thumbnail is looked for and not found still has its preview made in the
 * order the caller asked for. It used to be made after every item that skipped the lookup, so the
 * items on screen, the only ones whose type is known early enough to be looked up, were made last.
 */
void FilePreviewJobTest::testAMissedCacheLookupKeepsItsPlaceInTheQueue()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // Empty files, so that every one of them is refused for want of content instead of having a
    // thumbnailer run over it. What is under test is the order they are dealt with in, and an
    // empty file reaches that point the same way a full one does.
    const auto emptyFile = [&dir](const QString &name) {
        const QString path = dir.filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly)) {
            qFatal("Couldn't create %s", qPrintable(path));
        }
        file.close();
        KIO::UDSEntry entry;
        entry.reserve(4);
        entry.fastInsert(KIO::UDSEntry::UDS_NAME, name);
        entry.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, S_IFREG);
        entry.fastInsert(KIO::UDSEntry::UDS_SIZE, 0);
        entry.fastInsert(KIO::UDSEntry::UDS_MODIFICATION_TIME, QFileInfo(path).lastModified().toSecsSinceEpoch());
        return KFileItem(entry, QUrl::fromLocalFile(path));
    };

    // The first item is the one that gets looked up: its type is known, and nothing is cached for
    // it. The others have no type yet, so the lookup skips them.
    KFileItemList items;
    KFileItem lookedUp = emptyFile(QStringLiteral("00-looked-up.png"));
    lookedUp.determineMimeType();
    QVERIFY(lookedUp.isMimeTypeKnown());
    items.append(lookedUp);

    // Enough of them that the position in the queue outweighs the reordering a handful of
    // concurrent thumbnail workers can cause.
    const int others = 39;
    for (int i = 0; i < others; ++i) {
        const QString name = QStringLiteral("%1-other.png").arg(i + 1, 2, 10, QLatin1Char('0'));
        QFile file(dir.filePath(name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        items.append(KFileItem(QUrl::fromLocalFile(dir.filePath(name))));
    }

    QStringList plugins = PreviewJob::defaultPlugins();
    auto *job = new PreviewJob(items, QSize(256, 256), &plugins);
    job->setUiDelegate(nullptr);

    // Whatever becomes of each item, made or refused, the order it was dealt with in is the order
    // the outcomes arrive in.
    QStringList outcomes;
    connect(job, &PreviewJob::generated, this, [&outcomes](const KFileItem &item, const QImage &) {
        outcomes.append(item.url().fileName());
    });
    connect(job, &PreviewJob::failed, this, [&outcomes](const KFileItem &item) {
        outcomes.append(item.url().fileName());
    });

    QSignalSpy resultSpy(job, &KJob::result);
    QVERIFY(resultSpy.wait(60000));
    QCOMPARE(outcomes.count(), items.count());

    const int place = outcomes.indexOf(QStringLiteral("00-looked-up.png"));
    QVERIFY(place >= 0);
    // It was asked for first, so it is not left until after the rest.
    QVERIFY2(place < outcomes.count() / 2,
             qPrintable(QStringLiteral("dealt with %1 of %2: %3").arg(place + 1).arg(outcomes.count()).arg(outcomes.join(QLatin1Char(' ')))));
}

void FilePreviewJobTest::testForceCacheRefresh()
{
    // A cached thumbnail that is up to date by URI, modification time and size is
    // accepted normally, but rejected once a forced refresh is requested, so the
    // thumbnail is regenerated even though nothing in the file metadata changed.
    QTemporaryDir thumbRoot;
    QVERIFY(thumbRoot.isValid());

    const KFileItem item(QUrl::fromLocalFile(QStringLiteral("/tmp/does-not-matter.png")));
    const QByteArray origName = "file:///tmp/does-not-matter.png";
    const qint64 mtime = 1000000;
    const QImage thumb = makeCachedThumb(256, 256, origName, mtime, 256, 256);

    const auto makeJob = [&](bool forceCacheRefresh) {
        PreviewOptions options;
        options.size = QSize(256, 256);
        options.forceCacheRefresh = forceCacheRefresh;
        PreviewSetupData setupData;
        setupData.thumbRoot = thumbRoot.path();
        auto *job = new FilePreviewJob(item, FilePreviewJob::UnknownDeviceId, options, setupData);
        job->setAutoDelete(false);
        job->m_origName = origName;
        job->m_tOrig = QDateTime::fromSecsSinceEpoch(mtime);
        return job;
    };

    auto *normalJob = makeJob(false);
    QVERIFY(normalJob->isCacheValid(thumb));
    delete normalJob;

    auto *forcedJob = makeJob(true);
    QVERIFY(!forcedJob->isCacheValid(thumb));
    delete forcedJob;
}

// A PreviewJob reads up-to-date thumbnails of local files from the cache before
// it starts any FilePreviewJob. A forced refresh delivers a new preview instead
// of that cached one.
void FilePreviewJobTest::testForcedPreviewSkipsTheCachedThumbnail()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    KFileItem item = makeFileItem(dir.filePath(QStringLiteral("photo.png")));
    item.determineMimeType();
    const QSize size(256, 256);
    writeCachedThumbnail(item.targetUrl(), size, 1.0, item.time(KFileItem::ModificationTime).toSecsSinceEpoch(), item.size());
    const QString cachePath = ThumbnailCache::filePath(cacheUri(item), ThumbnailCache::rootPath(), size, 1.0);

    const auto deliversCachedThumbnail = [&](bool forceCacheRefresh) {
        QStringList plugins = PreviewJob::defaultPlugins();
        auto *job = new PreviewJob(KFileItemList{item}, size, &plugins);
        job->setUiDelegate(nullptr);
        job->setForceCacheRefresh(forceCacheRefresh);
        bool cached = false;
        connect(job, &PreviewJob::generated, this, [&cached](const KFileItem &, const QImage &image) {
            cached = image.pixelColor(0, 0) == QColor(Qt::blue);
        });
        QSignalSpy resultSpy(job, &KJob::result);
        resultSpy.wait(30000);
        return cached;
    };

    if (!deliversCachedThumbnail(false)) {
        QSKIP("No thumbnailer for PNG files caches its thumbnails here");
    }
    QVERIFY(!deliversCachedThumbnail(true));
    QFile::remove(cachePath);
}

void FilePreviewJobTest::testRootPathIsClean()
{
    const QString root = ThumbnailCache::rootPath();
    QVERIFY(root.endsWith(QLatin1String("/thumbnails/")));
    QCOMPARE(QDir::cleanPath(root) + QLatin1Char('/'), root);
}

void FilePreviewJobTest::testCacheContains_data()
{
    QTest::addColumn<QString>("relativePath"); // of the file, from the directory the cache lies in
    QTest::addColumn<QString>("rootSpelling"); // how the root of the cache is written, %1 the directory
    QTest::addColumn<bool>("expected");

    QTest::newRow("thumbnail") << QStringLiteral("thumbnails/normal/a.png") << QStringLiteral("%1/thumbnails/") << true;
    QTest::newRow("tier directory") << QStringLiteral("thumbnails/normal") << QStringLiteral("%1/thumbnails/") << true;
    QTest::newRow("root without trailing slash") << QStringLiteral("thumbnails/normal/a.png") << QStringLiteral("%1/thumbnails") << true;
    // XDG_CACHE_HOME=~/.cache/ gives a root of ~/.cache//thumbnails/, bug of thumbnails of thumbnails
    QTest::newRow("doubled slash in root") << QStringLiteral("thumbnails/normal/a.png") << QStringLiteral("%1//thumbnails/") << true;
#ifndef Q_OS_WIN
    // QFile::link() makes a .lnk shortcut on Windows, which no path is resolved through
    QTest::newRow("through a symlink") << QStringLiteral("link/normal/a.png") << QStringLiteral("%1/thumbnails/") << true;
    QTest::newRow("root through a symlink") << QStringLiteral("thumbnails/normal/a.png") << QStringLiteral("%1/link/") << true;
#endif
    QTest::newRow("the cache directory itself") << QStringLiteral("thumbnails") << QStringLiteral("%1/thumbnails/") << false;
    QTest::newRow("sibling with the same prefix") << QStringLiteral("thumbnails-old/normal/a.png") << QStringLiteral("%1/thumbnails/") << false;
    QTest::newRow("elsewhere") << QStringLiteral("pictures/a.png") << QStringLiteral("%1/thumbnails/") << false;
}

void FilePreviewJobTest::testCacheContains()
{
    QFETCH(QString, relativePath);
    QFETCH(QString, rootSpelling);
    QFETCH(bool, expected);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QDir().mkpath(dir.filePath(QStringLiteral("thumbnails/normal"))));
    QVERIFY(QDir().mkpath(dir.filePath(QStringLiteral("thumbnails-old/normal"))));
    QVERIFY(QDir().mkpath(dir.filePath(QStringLiteral("pictures"))));
    // A path is only resolved through a symlink when the file exists, as the file of a preview does
    for (const QString &path : {QStringLiteral("thumbnails/normal/a.png"), QStringLiteral("thumbnails-old/normal/a.png"), QStringLiteral("pictures/a.png")}) {
        QFile file(dir.filePath(path));
        QVERIFY(file.open(QIODevice::WriteOnly));
    }
#ifndef Q_OS_WIN
    QVERIFY(QFile::link(dir.filePath(QStringLiteral("thumbnails")), dir.filePath(QStringLiteral("link"))));
#endif

    QCOMPARE(ThumbnailCache::contains(dir.filePath(relativePath), rootSpelling.arg(dir.path())), expected);
}

void FilePreviewJobTest::testCacheContainsWithoutTheFilesystem_data()
{
    QTest::addColumn<QString>("relativePath"); // of the file, from the directory the cache lies in
    QTest::addColumn<QString>("rootSpelling"); // how the root of the cache is written, %1 the directory
    QTest::addColumn<bool>("expected");

    QTest::newRow("thumbnail") << QStringLiteral("thumbnails/normal/a.png") << QStringLiteral("%1/thumbnails/") << true;
    QTest::newRow("doubled slash in root") << QStringLiteral("thumbnails/normal/a.png") << QStringLiteral("%1//thumbnails/") << true;
    QTest::newRow("doubled slash in path") << QStringLiteral("thumbnails//normal/a.png") << QStringLiteral("%1/thumbnails/") << true;
    QTest::newRow("dot in path") << QStringLiteral("thumbnails/./normal/a.png") << QStringLiteral("%1/thumbnails/") << true;
    QTest::newRow("dot-dot in path") << QStringLiteral("pictures/../thumbnails/normal/a.png") << QStringLiteral("%1/thumbnails/") << true;
    QTest::newRow("dot-dot out of the cache") << QStringLiteral("thumbnails/../pictures/a.png") << QStringLiteral("%1/thumbnails/") << false;
    QTest::newRow("dot-dot in root") << QStringLiteral("thumbnails/normal/a.png") << QStringLiteral("%1/pictures/../thumbnails") << true;
    QTest::newRow("sibling with the same prefix") << QStringLiteral("thumbnails-old/normal/a.png") << QStringLiteral("%1/thumbnails/") << false;
}

/**
 * Whether a path lies in the cache is settled on its spelling alone wherever it can be, before
 * anything is looked up on a filesystem that may be remote and slow: none of these paths exist.
 */
void FilePreviewJobTest::testCacheContainsWithoutTheFilesystem()
{
    QFETCH(QString, relativePath);
    QFETCH(QString, rootSpelling);
    QFETCH(bool, expected);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString missing = dir.filePath(QStringLiteral("missing"));
    QVERIFY(!QFileInfo::exists(missing));

    QCOMPARE(ThumbnailCache::contains(missing + QLatin1Char('/') + relativePath, rootSpelling.arg(missing)), expected);
}

#ifndef Q_OS_WIN
void FilePreviewJobTest::testCacheContainsThroughSymlinks_data()
{
    QTest::addColumn<QString>("relativePath"); // of the file, from the directory the cache lies in
    QTest::addColumn<QString>("rootSpelling"); // how the root of the cache is written, %1 the directory
    QTest::addColumn<bool>("expected");

    // Only the file needs resolving, the root is spelled as it is on disk
    QTest::newRow("file through a symlink") << QStringLiteral("link/normal/a.png") << QStringLiteral("%1/thumbnails/") << true;
    // The file needs no resolving, the root does
    QTest::newRow("root through a symlink") << QStringLiteral("thumbnails/normal/a.png") << QStringLiteral("%1/link/") << true;
    QTest::newRow("both through a symlink") << QStringLiteral("link/normal/a.png") << QStringLiteral("%1/link/") << true;
    QTest::newRow("file right in the root through a symlink") << QStringLiteral("link/a.png") << QStringLiteral("%1/thumbnails/") << true;
    // A file that does not exist cannot be resolved, so no symlink leads it into the cache
    QTest::newRow("missing file through a symlink") << QStringLiteral("link/normal/missing.png") << QStringLiteral("%1/thumbnails/") << false;
    QTest::newRow("missing file, root through a symlink") << QStringLiteral("thumbnails/normal/missing.png") << QStringLiteral("%1/link/") << false;
    QTest::newRow("elsewhere, root through a symlink") << QStringLiteral("pictures/a.png") << QStringLiteral("%1/link/") << false;
    QTest::newRow("root is a dangling symlink") << QStringLiteral("thumbnails/normal/a.png") << QStringLiteral("%1/dangling/") << false;
    // The image itself is a symlink, rather than a directory on its path
    QTest::newRow("image is a symlink into the cache") << QStringLiteral("pictures/into-cache.png") << QStringLiteral("%1/thumbnails/") << true;
    QTest::newRow("image is a symlink into the cache, root through a symlink")
        << QStringLiteral("pictures/into-cache.png") << QStringLiteral("%1/link/") << true;
    QTest::newRow("image is a symlink elsewhere") << QStringLiteral("pictures/elsewhere.png") << QStringLiteral("%1/thumbnails/") << false;
    QTest::newRow("image is a symlink elsewhere, root through a symlink") << QStringLiteral("pictures/elsewhere.png") << QStringLiteral("%1/link/") << false;
}

/**
 * The cache or the file may be reached through a symbolic link; as the file of a preview exists,
 * resolving it finds where it lies.
 */
void FilePreviewJobTest::testCacheContainsThroughSymlinks()
{
    QFETCH(QString, relativePath);
    QFETCH(QString, rootSpelling);
    QFETCH(bool, expected);

    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    // The temporary directory may itself be reached through a symlink, as /tmp is on some systems
    const QString dir = QDir(tempDir.path()).canonicalPath();
    QVERIFY(QDir().mkpath(dir + QStringLiteral("/thumbnails/normal")));
    QVERIFY(QDir().mkpath(dir + QStringLiteral("/pictures")));
    QVERIFY(QFile::link(dir + QStringLiteral("/thumbnails"), dir + QStringLiteral("/link")));
    QVERIFY(QFile::link(dir + QStringLiteral("/nowhere"), dir + QStringLiteral("/dangling")));
    for (const QString &path : {QStringLiteral("/thumbnails/a.png"), QStringLiteral("/thumbnails/normal/a.png"), QStringLiteral("/pictures/a.png")}) {
        QFile file(dir + path);
        QVERIFY(file.open(QIODevice::WriteOnly));
    }
    QVERIFY(QFile::link(dir + QStringLiteral("/thumbnails/normal/a.png"), dir + QStringLiteral("/pictures/into-cache.png")));
    QVERIFY(QFile::link(dir + QStringLiteral("/pictures/a.png"), dir + QStringLiteral("/pictures/elsewhere.png")));

    QCOMPARE(ThumbnailCache::contains(dir + QLatin1Char('/') + relativePath, rootSpelling.arg(dir)), expected);
}
#endif

/**
 * A file of the thumbnail cache gets a preview, but it is not written to the cache: it would be a
 * thumbnail of a thumbnail, and looking at the cache would fill it with ever more of them.
 */
void FilePreviewJobTest::testFileOfTheCacheIsNotCached()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString cacheDir = dir.filePath(QStringLiteral("thumbnails/normal"));
    QVERIFY(QDir().mkpath(cacheDir));
    QVERIFY(QDir().mkpath(dir.filePath(QStringLiteral("pictures"))));

    PreviewOptions options;
    options.size = QSize(128, 128);

    PreviewSetupData setupData;
    // Spelled as a trailing slash in XDG_CACHE_HOME spells it
    setupData.thumbRoot = dir.path() + QStringLiteral("//thumbnails/");
    const KPluginMetaData plugin(QJsonObject{{QStringLiteral("KPlugin"), QJsonObject{{QStringLiteral("Id"), QStringLiteral("testthumbnail")}}}},
                                 QStringLiteral("testthumbnail"));
    setupData.pluginByMimeTable.insert(QStringLiteral("image/png"), plugin);

    auto thumbPathFor = [&](const QString &path) {
        const KFileItem item = makeFileItem(path);
        FilePreviewJob job(item, FilePreviewJob::UnknownDeviceId, options, setupData);
        job.setAutoDelete(false);
        if (!job.preparePluginForMimetype(QStringLiteral("image/png"))) {
            return QStringLiteral("<no plugin>");
        }
        return job.m_thumbPath;
    };

    QCOMPARE(thumbPathFor(cacheDir + QStringLiteral("/0123456789abcdef.png")), QString());
    QVERIFY(!thumbPathFor(dir.filePath(QStringLiteral("pictures/photo.png"))).isEmpty());
}

void FilePreviewJobTest::testStandardThumbnailerGetsEachPathAsOneArgument_data()
{
    QTest::addColumn<QString>("arguments");

    QTest::newRow("plain field codes") << QStringLiteral("--input %i --output %o");
    QTest::newRow("quoted field codes") << QStringLiteral(R"(--input "%i" --output "%o")");
}

/**
 * A thumbnailer from a .thumbnailer file receives the input and output files as one argument
 * each, also when the file name holds quotes and spaces.
 */
void FilePreviewJobTest::testStandardThumbnailerGetsEachPathAsOneArgument()
{
#ifdef Q_OS_WIN
    QSKIP("The test thumbnailer is a shell script");
#endif
    QFETCH(QString, arguments);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // The thumbnailer copies the input file to the output file when it gets exactly
    // --input <existing file> --output <file>.
    const QString thumbnailer = dir.filePath(QStringLiteral("thumbnailer.sh"));
    QFile script(thumbnailer);
    QVERIFY(script.open(QIODevice::WriteOnly));
    script.write(R"(#!/bin/sh
[ "$#" -eq 4 ] && [ "$1" = --input ] && [ -f "$2" ] && [ "$3" = --output ] && cp "$2" "$4"
)");
    script.close();
    QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    const QString inputFile = dir.filePath(QStringLiteral(R"(it's a "quoted" name.png)"));
    QImage image(16, 16, QImage::Format_RGB32);
    image.fill(Qt::red);
    QVERIFY(image.save(inputFile, "PNG"));

    auto *job = new KIO::StandardThumbnailJob(thumbnailer + QLatin1Char(' ') + arguments, 16, 1.0, inputFile, dir.path());
    QSignalSpy dataSpy(job, &KIO::StandardThumbnailJob::data);
    QSignalSpy resultSpy(job, &KJob::result);
    job->start();

    QVERIFY(resultSpy.wait());
    QCOMPARE(dataSpy.count(), 1);
    QCOMPARE(dataSpy.first().at(1).value<QImage>().size(), QSize(16, 16));
}

void FilePreviewJobTest::testAFailedDownloadLeavesNoLocalCopy()
{
    auto job = previewOfRemoteFile(QStringLiteral("fails.mp4"));
    job->createThumbnailViaLocalCopy(job->m_fileItem.url());
    QSignalSpy resultSpy(job.get(), &KJob::result);
    QVERIFY(resultSpy.wait());
    QCOMPARE(job->error(), int(KIO::ERR_CONNECTION_BROKEN));

    // The worker keeps the 8 KiB it received, as it does for a download that can be resumed. They
    // are in the copy itself, not in a ".part" file, and the job removes them with the copy.
    const QString copy = job->m_tempName;
    QTRY_VERIFY(QFileInfo::exists(copy));
    QVERIFY(!QFileInfo::exists(copy + QLatin1String(".part")));
    job.reset();
    // On Windows the worker can still have the copy open, and its removal is tried again.
    QTRY_VERIFY(!QFileInfo::exists(copy));
    QTRY_VERIFY(QDir(localCopiesOfThisProcess()).isEmpty());
}

void FilePreviewJobTest::testAKilledPreviewStopsItsDownload()
{
    auto job = previewOfRemoteFile(QStringLiteral("slow.mp4"));
    job->createThumbnailViaLocalCopy(job->m_fileItem.url());
    const QString copy = job->m_tempName;
    QTRY_VERIFY(QFileInfo::exists(copy));

    QVERIFY(job->kill());
    job.reset();

    // A download that went on would complete within 1 s and leave the whole file.
    QTest::qWait(1500);
    QTRY_VERIFY(!QFileInfo::exists(copy));
    QTRY_VERIFY(QDir(localCopiesOfThisProcess()).isEmpty());
}

#ifndef Q_OS_WIN
void FilePreviewJobTest::testLocalCopiesOfEndedProcessesAreRemoved()
{
    // A process that ran and ended, a process that runs, and a folder that no process owns
    QProcess process;
    process.start(QStringLiteral("true"), {});
    QVERIFY(process.waitForStarted());
    const qint64 endedPid = process.processId();
    QVERIFY(process.waitForFinished());
    const QString endedProcessCopies = localCopiesRoot() + QString::number(endedPid);
    const QString runningProcessCopies = localCopiesRoot() + QString::number(getppid());
    const QString otherFolder = localCopiesRoot() + QStringLiteral("other");
    for (const QString &folder : {endedProcessCopies, runningProcessCopies, otherFolder}) {
        QVERIFY(QDir().mkpath(folder));
        QFile leftover(folder + QStringLiteral("/leftover.mp4.part"));
        QVERIFY(leftover.open(QIODevice::WriteOnly));
    }
    const auto cleanup = qScopeGuard([&] {
        QDir(runningProcessCopies).removeRecursively();
        QDir(otherFolder).removeRecursively();
    });

    // The folders are looked at when this process creates its own folder.
    QDir(localCopiesOfThisProcess()).removeRecursively();
    auto job = previewOfRemoteFile(QStringLiteral("fails.mp4"));
    job->createThumbnailViaLocalCopy(job->m_fileItem.url());
    QSignalSpy resultSpy(job.get(), &KJob::result);
    QVERIFY(resultSpy.wait());

    QVERIFY(!QFileInfo::exists(endedProcessCopies));
    QVERIFY(QFileInfo::exists(runningProcessCopies + QStringLiteral("/leftover.mp4.part")));
    QVERIFY(QFileInfo::exists(otherFolder + QStringLiteral("/leftover.mp4.part")));
}
#endif
