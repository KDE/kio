/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2026 Aviral Garg <gargaviral99@gmail.com>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include "kpropertiesdialogbuiltin_p.h"

#include <KFileItem>

#include <QCryptographicHash>
#include <QFile>
#include <QFutureWatcher>
#include <QPromise>
#include <QTemporaryDir>
#include <QTest>
#include <QtConcurrent>

using KDEPrivate::KChecksumsPlugin;

/*
   KChecksumsPlugin::computeChecksum is what the Checksums tab of the file
   properties dialog runs, so it is the whole cost of asking for the SHA-256 of
   a disc image. It reads the file in fixed chunks and reports progress as it
   goes, and both of those are per chunk, so the chunk size decides how many
   times the per-chunk work is paid. See bug 524462.
*/
class KChecksumsBenchmark : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void sha256();
    void matchesQCryptographicHash_data();
    void matchesQCryptographicHash();

private:
    QString writeFile(const QString &name, qint64 size);

    QTemporaryDir m_dir;
};

QString KChecksumsBenchmark::writeFile(const QString &name, qint64 size)
{
    const QString path = m_dir.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return {};
    }

    // Not random, but not a single repeated byte either, so a reader that
    // loses or reorders a chunk changes the digest.
    QByteArray block(64 * 1024, Qt::Uninitialized);
    for (int i = 0; i < block.size(); ++i) {
        block[i] = char(i * 7 + 11);
    }

    qint64 written = 0;
    while (written < size) {
        const qint64 n = qMin<qint64>(block.size(), size - written);
        if (file.write(block.constData(), n) != n) {
            return {};
        }
        written += n;
    }
    file.close();
    return path;
}

void KChecksumsBenchmark::initTestCase()
{
    QVERIFY(m_dir.isValid());
}

void KChecksumsBenchmark::sha256()
{
    // Large enough that the per-chunk work dominates the measurement, small
    // enough to stay polite in CI.
    const QString path = writeFile(QStringLiteral("bench.bin"), 16 * 1024 * 1024);
    QVERIFY(!path.isEmpty());

    const KFileItemList items{KFileItem(QUrl::fromLocalFile(path))};

    QBENCHMARK {
        QPromise<KChecksumsPlugin::CheckType> promise;
        promise.start();
        KChecksumsPlugin::computeChecksum(promise, QCryptographicHash::Sha256, items);
        promise.finish();
    }
}

void KChecksumsBenchmark::matchesQCryptographicHash_data()
{
    QTest::addColumn<qint64>("size");

    // Either side of the chunk boundary, so a reader that mishandles a short
    // final read or an exact multiple is caught.
    QTest::newRow("empty") << qint64(0);
    QTest::newRow("one byte") << qint64(1);
    QTest::newRow("just under one chunk") << qint64(64 * 1024 - 1);
    QTest::newRow("exactly one chunk") << qint64(64 * 1024);
    QTest::newRow("just over one chunk") << qint64(64 * 1024 + 1);
    QTest::newRow("several chunks and a remainder") << qint64(3 * 64 * 1024 + 517);
}

void KChecksumsBenchmark::matchesQCryptographicHash()
{
    QFETCH(qint64, size);

    const QString path = writeFile(QStringLiteral("sized-%1.bin").arg(size), size);
    QVERIFY(!path.isEmpty());

    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCryptographicHash reference(QCryptographicHash::Sha256);
    QVERIFY(reference.addData(&file));
    const QString expected = QString::fromLatin1(reference.result().toHex());

    QPromise<KChecksumsPlugin::CheckType> promise;
    promise.start();
    KChecksumsPlugin::computeChecksum(promise, QCryptographicHash::Sha256, KFileItemList{KFileItem(QUrl::fromLocalFile(path))});
    promise.finish();

    const QFuture<KChecksumsPlugin::CheckType> future = promise.future();
    QCOMPARE(future.resultCount(), 1);
    QCOMPARE(future.result().first, expected);
}

QTEST_MAIN(KChecksumsBenchmark)

#include "kchecksums_benchmark.moc"
