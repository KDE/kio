/*
    SPDX-FileCopyrightText: 2026 Peder Bergan

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include <KCoreDirLister>
#include <KIO/ListJob>

#include <QCoreApplication>
#include <QPointer>
#include <QTemporaryDir>
#include <QTest>

class TestLister : public KCoreDirLister
{
public:
    QPointer<KIO::ListJob> job;

    void jobStarted(KIO::ListJob *listJob) override
    {
        job = listJob;
    }
};

class KCoreDirListerShutdownTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cancelAtShutdown()
    {
        QPointer<KIO::ListJob> job;
        {
            int argc = 1;
            char name[] = "kcoredirlistershutdowntest";
            char *argv[] = {name, nullptr};
            QCoreApplication app(argc, argv);
            QTemporaryDir dir;
            QVERIFY(dir.isValid());

            // Destroy the lister without giving the event loop another turn.
            TestLister lister;
            QVERIFY(lister.openUrl(QUrl::fromLocalFile(dir.path())));
            job = lister.job;
            QVERIFY(job);
        }
        QVERIFY(!job);
    }
};

QTEST_APPLESS_MAIN(KCoreDirListerShutdownTest)

#include "kcoredirlistershutdowntest.moc"
