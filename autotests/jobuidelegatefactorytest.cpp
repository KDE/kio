/*
    SPDX-FileCopyrightText: 2026 Hugo Delaunay <me@skyost.eu>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include <KFile>
#include <KIO/AskUserActionInterface>
#include <KIO/JobUiDelegate>
#include <KIO/JobUiDelegateExtension>
#include <KIO/JobUiDelegateFactory>
#include <KIO/StoredTransferJob>

#include "worker_p.h"
#include "workerbase.h"
#include "workerfactory.h"

#include <QApplication>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTest>

#include <atomic>
#include <memory>
#include <type_traits>

class JobUiDelegateFactoryTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void createDelegate_data();
    void createDelegate();
    void rejectSslErrorsWithoutHandler();
};

void JobUiDelegateFactoryTest::initTestCase()
{
    QStandardPaths::setTestModeEnabled(true);
    // Keep KIOWidgets linked even in the non-widget test processes.
    QVERIFY(KFile::isDefaultView(KFile::Default));
    constexpr bool hasWidgets = std::is_same_v<TEST_APPLICATION, QApplication>;
    QCOMPARE(KIO::defaultJobUiDelegateFactory() != nullptr, hasWidgets);
    QCOMPARE(KIO::defaultJobUiDelegateExtension() != nullptr, hasWidgets);
}

void JobUiDelegateFactoryTest::createDelegate_data()
{
    QTest::addColumn<bool>("withFlags");
    QTest::newRow("default") << false;
    QTest::newRow("flags") << true;
}

void JobUiDelegateFactoryTest::createDelegate()
{
    QFETCH(bool, withFlags);
    std::unique_ptr<KJobUiDelegate> delegate(withFlags ? KIO::createDefaultJobUiDelegate(KJobUiDelegate::AutoHandlingEnabled, nullptr)
                                                     : KIO::createDefaultJobUiDelegate());
    if constexpr (std::is_same_v<TEST_APPLICATION, QApplication>) {
        QVERIFY(qobject_cast<KIO::JobUiDelegate *>(delegate.get()));
        QVERIFY(delegate->findChild<KIO::AskUserActionInterface *>(QString(), Qt::FindDirectChildrenOnly));
    } else {
        QVERIFY(!delegate);
    }
}

void JobUiDelegateFactoryTest::rejectSslErrorsWithoutHandler()
{
    auto answer = std::make_shared<std::atomic<int>>(-1);
    class Factory : public KIO::WorkerFactory
    {
    public:
        explicit Factory(const std::shared_ptr<std::atomic<int>> &answer)
            : m_answer(answer)
        {
        }

        std::unique_ptr<KIO::WorkerBase> createWorker(const QByteArray &pool, const QByteArray &app) override
        {
            class SslWorker : public KIO::WorkerBase
            {
            public:
                SslWorker(const QByteArray &pool, const QByteArray &app, const std::shared_ptr<std::atomic<int>> &answer)
                    : WorkerBase(QByteArrayLiteral("kio-test-ssl"), pool, app)
                    , m_answer(answer)
                {
                }

                KIO::WorkerResult get(const QUrl &) override
                {
                    *m_answer = sslError({{QStringLiteral("hostname"), QStringLiteral("example.invalid")}});
                    return KIO::WorkerResult::fail(KIO::ERR_USER_CANCELED);
                }

            private:
                std::shared_ptr<std::atomic<int>> m_answer;
            };
            return std::make_unique<SslWorker>(pool, app, m_answer);
        }

    private:
        std::shared_ptr<std::atomic<int>> m_answer;
    };

    auto factory = std::make_shared<Factory>(answer);
    KIO::Worker::setTestWorkerFactory(factory);
    std::unique_ptr<KIO::StoredTransferJob> job(KIO::storedGet(QUrl(QStringLiteral("kio-test-ssl://example.invalid")), KIO::NoReload, KIO::HideProgressInfo));
    job->setAutoDelete(false);
    if constexpr (std::is_same_v<TEST_APPLICATION, QApplication>) {
        // Also cover widget applications that deliberately disable the UI delegate.
        job->setUiDelegate(nullptr);
    }
    QVERIFY(!job->uiDelegate());

    QSignalSpy finished(job.get(), &KJob::result);
    const bool completed = finished.wait(10000);
    if (!completed) {
        job->kill();
    }
    QVERIFY2(completed, "The worker did not receive an SSL error response");
    QCOMPARE(answer->load(), 0);
    QCOMPARE(job->error(), KIO::ERR_USER_CANCELED);
}

int main(int argc, char **argv)
{
    TEST_APPLICATION app(argc, argv);
    JobUiDelegateFactoryTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "jobuidelegatefactorytest.moc"
