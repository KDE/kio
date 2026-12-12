/*
    This file is part of the KDE libraries
    SPDX-FileCopyrightText: 2000 Stephan Kulow <coolo@kde.org>
    SPDX-FileCopyrightText: 2000-2006 David Faure <faure@kde.org>
    SPDX-FileCopyrightText: 2000 Waldo Bastian <bastian@kde.org>
    SPDX-FileCopyrightText: 2021 Ahmad Samir <a.samirh78@gmail.com>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include "copyjob.h"
#include "../utils_p.h"
#include "batchcopypackets_p.h"
#include "batchtrashpackets_p.h"
#include "copyjob_p.h"
#include "deletejob.h"
#include "filecopyjob.h"
#include "filecopyjob_p.h"
#include "global.h"
#include "job.h" // buildErrorString
#include "kcoredirlister.h"
#include "kfileitem.h"
#include "kiocoredebug.h"
#include "kioglobal_p.h"
#include "listjob.h"
#include "mkdirjob.h"
#include "simplejob.h"
#include "specialjob.h"
#include "statjob.h"
#include <cerrno>
#include <ranges>

#include <KConfigGroup>
#include <KDesktopFile>
#include <KLocalizedString>

#include "kprotocolmanager.h"
#include "worker_p.h"
#include <KDirWatch>

#include "askuseractioninterface.h"
#include "jobuidelegateextension.h"
#include <kio/jobuidelegatefactory.h>

#include "kdirnotify.h"

#ifdef Q_OS_UNIX
#include <utime.h>
#endif

#include <KMountPoint>

#include <QDataStream>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QQueue>
#include <QSet>
#include <QTemporaryFile>
#include <QTimeZone>
#include <QTimer>

#include <sys/stat.h> // mode_t

#include "job_p.h"
#include <KFileSystemType>
#include <KFileUtils>
#include <KIO/FileSystemFreeSpaceJob>

#include <list>
#include <optional>
#include <set>

#include <QLoggingCategory>
Q_DECLARE_LOGGING_CATEGORY(KIO_COPYJOB_DEBUG)
Q_LOGGING_CATEGORY(KIO_COPYJOB_DEBUG, "kf.kio.core.copyjob", QtWarningMsg)

using namespace KIO;

// this will update the report dialog with 5 Hz, I think this is fast enough, aleXXX
static constexpr std::chrono::milliseconds s_defaultReportTimeout = std::chrono::milliseconds(200);
#ifdef BUILD_TESTING
static std::chrono::milliseconds s_reportTimeout = s_defaultReportTimeout;
#else
static constexpr std::chrono::milliseconds s_reportTimeout = s_defaultReportTimeout;
#endif

#if !defined(NAME_MAX)
#if defined(_MAX_FNAME)
static constexpr int NAME_MAX = _MAX_FNAME; // For Windows
#else
static constexpr NAME_MAX = 0;
#endif
#endif

enum DestinationState {
    DEST_NOT_STATED,
    DEST_IS_DIR,
    DEST_IS_FILE,
    DEST_DOESNT_EXIST,
};

/*
 * States:
 *     STATE_INITIAL the constructor was called
 *     STATE_STATING for the dest
 *     statCurrentSrc then does, for each src url:
 *      STATE_TRASHING_BATCH for a run of local files moved to the trash
 *      STATE_RENAMING if direct rename looks possible
 *         (on already exists, and user chooses rename, TODO: go to STATE_RENAMING again)
 *      STATE_STATING
 *         and then, if dir -> STATE_LISTING (filling 'd->dirsToCopy' and 'd->filesToCopy')
 *     STATE_CREATING_DIRS (createNextDir, iterating over 'd->dirsToCopy')
 *          if conflict: STATE_CONFLICT_CREATING_DIRS
 *     STATE_COPYING_FILES (copyNextFile, iterating over 'd->filesToCopy')
 *          if conflict: STATE_CONFLICT_COPYING_FILES
 *     STATE_SETTING_DIR_ATTRIBUTES (setNextDirAttribute, iterating over d->m_directoriesCopied)
 *     STATE_FLUSHING (flushDestination) (if files were copied to a local folder)
 *     STATE_DELETING_SOURCES (deleteKeptSources) (if moving files that waited for the flush)
 *     STATE_DELETING_DIRS (deleteNextDir) (if moving)
 *     done.
 */
enum CopyJobState {
    STATE_INITIAL,
    STATE_STATING,
    STATE_RENAMING,
    STATE_TRASHING_BATCH,
    STATE_LISTING,
    STATE_CREATING_DIRS,
    STATE_CONFLICT_CREATING_DIRS,
    STATE_COPYING_FILES,
    STATE_COPYING_FILES_BATCH,
    STATE_CONFLICT_COPYING_FILES,
    STATE_SETTING_DIR_ATTRIBUTES,
    STATE_FLUSHING,
    STATE_DELETING_SOURCES,
    STATE_DELETING_DIRS,
};

static QUrl addPathToUrl(const QUrl &url, const QString &relPath)
{
    QUrl u(url);
    u.setPath(Utils::concatPaths(url.path(), relPath));
    return u;
}

static bool compareUrls(const QUrl &srcUrl, const QUrl &destUrl)
{
    /* clang-format off */
    return srcUrl.scheme() == destUrl.scheme()
        && srcUrl.host() == destUrl.host()
        && srcUrl.port() == destUrl.port()
        && srcUrl.userName() == destUrl.userName()
        && srcUrl.password() == destUrl.password();
    /* clang-format on */
}

static void cleanMsdosDestName(QString &name)
{
    for (const char c : KIOPrivate::msdosInvalidChars()) {
        name.replace(QLatin1Char(c), QLatin1String("_"));
    }
}

static void cleanMsdosDestFileName(QUrl &url)
{
    QString fileName = url.fileName();
    const int len = fileName.size();
    cleanMsdosDestName(fileName);
    QString path = url.path();
    path.replace(path.size() - len, len, fileName);
    url.setPath(path);
}

static bool isFatFs(KFileSystemType::Type fsType)
{
    return fsType == KFileSystemType::Fat || fsType == KFileSystemType::Exfat;
}

// FAT32 limits a file to 4 GiB - 1. A file of unknown size counts as small enough.
static bool isTooLargeForFat32(KIO::filesize_t size)
{
    return size != KIO::invalidFilesize && size > 0xFFFFFFFF;
}

static QString symlinkSupportMsg(const QString &path, const QString &fsName)
{
    const QString msg = i18nc(
        "The first arg is the path to the symlink that couldn't be created, the second"
        "arg is the filesystem type (e.g. vfat, exfat)",
        "Could not create symlink \"%1\".\n"
        "The destination filesystem (%2) doesn't support symlinks.",
        path,
        fsName);
    return msg;
}

static QString invalidCharsSupportMsg(const QString &path, const QString &fsName, bool isDir = false)
{
    QString msg;
    if (isDir) {
        msg = i18n(
            "Could not create \"%1\".\n"
            "The destination filesystem (%2) disallows the following characters in folder names: %3\n"
            "Selecting Replace will replace any invalid characters (in the destination folder name) with an underscore \"_\".",
            path,
            fsName,
            KIOPrivate::msdosInvalidChars());
    } else {
        msg = i18n(
            "Could not create \"%1\".\n"
            "The destination filesystem (%2) disallows the following characters in file names: %3\n"
            "Selecting Replace will replace any invalid characters (in the destination file name) with an underscore \"_\".",
            path,
            fsName,
            KIOPrivate::msdosInvalidChars());
    }

    return msg;
}

#ifdef BUILD_TESTING
// The number of batch copy commands sent by every CopyJob of the process.
static int s_batchCopyCommandsSent = 0;
// The number of files that every CopyJob of the process copied with a file_copy job of their own.
static int s_fileCopyJobsStarted = 0;
// The number of batch trash commands sent by every CopyJob of the process.
static int s_batchTrashCommandsSent = 0;
// The filesystem type of every local destination, in place of the real one.
static std::optional<KFileSystemType::Type> s_destinationFileSystemType;

void KIO::TestPrivate::setReportTimeout(std::chrono::milliseconds timeout)
{
    s_reportTimeout = timeout;
}

int KIO::TestPrivate::batchCopyCommandsSent()
{
    return s_batchCopyCommandsSent;
}

int KIO::TestPrivate::batchTrashCommandsSent()
{
    return s_batchTrashCommandsSent;
}

int KIO::TestPrivate::fileCopyJobsStarted()
{
    return s_fileCopyJobsStarted;
}

void KIO::TestPrivate::setDestinationFileSystemType(std::optional<KFileSystemType::Type> type)
{
    s_destinationFileSystemType = type;
}
#endif

// KFileSystemType::fileSystemType(), or the type that a test set.
static KFileSystemType::Type destinationFileSystemType(const QString &path)
{
#ifdef BUILD_TESTING
    if (s_destinationFileSystemType) {
        return *s_destinationFileSystemType;
    }
#endif
    return KFileSystemType::fileSystemType(path);
}

struct CopyInfo {
    QUrl uSource;
    QUrl uDest;
    QString linkDest; // for symlinks only
    int permissions = -1;
    int gid = -1;
    int uid = -1;
    QDateTime ctime;
    QDateTime mtime;
    KIO::filesize_t size; // 0 for dirs
    bool isRegularFile = false; // the source is a regular file
    bool deferred = false; // a batch deferred this file
};

class KIO::CopyJobPrivate : public KIO::JobPrivate
{
public:
    CopyJobPrivate(const QList<QUrl> &src, const QUrl &dest, CopyJob::CopyMode mode, bool asMethod)
        : m_globalDest(dest)
        , m_globalDestinationState(DEST_NOT_STATED)
        , m_defaultPermissions(false)
        , m_bURLDirty(false)
        , m_mode(mode)
        , m_asMethod(asMethod)
        , destinationState(DEST_NOT_STATED)
        , state(STATE_INITIAL)
        , m_freeSpace(-1)
        , m_totalSize(0)
        , m_processedSize(0)
        , m_fileProcessedSize(0)
        , m_processedFiles(0)
        , m_processedDirs(0)
        , m_srcList(src)
        , m_currentStatSrc(m_srcList.constBegin())
        , m_bCurrentOperationIsLink(false)
        , m_bSingleFileCopy(false)
        , m_bOnlyRenames(mode == CopyJob::Move)
        , m_dest(dest)
        , m_bAutoRenameFiles(false)
        , m_bAutoRenameDirs(false)
        , m_bAutoSkipFiles(false)
        , m_bAutoSkipDirs(false)
        , m_bOverwriteAllFiles(false)
        , m_bOverwriteAllDirs(false)
        , m_bOverwriteWhenOlder(false)
        , m_conflictError(0)
        , m_reportTimer(nullptr)
    {
    }

    // This is the dest URL that was initially given to CopyJob
    // It is copied into m_dest, which can be changed for a given src URL
    // (when using the RENAME dialog in slotResult),
    // and which will be reset for the next src URL.
    QUrl m_globalDest;
    // The state info about that global dest
    DestinationState m_globalDestinationState;
    // Cached filesystem type of m_globalDest. It is invariant once the destination has been stated.
    std::optional<KFileSystemType::Type> m_globalDestFsType;
    // See setDefaultPermissions
    bool m_defaultPermissions;
    // Whether URLs changed (and need to be emitted by the next slotReport call)
    bool m_bURLDirty;
    // Used after copying all the files into the dirs, to set mtime (TODO: and permissions?)
    // after the copy is done
    std::list<CopyInfo> m_directoriesCopied;
    std::list<CopyInfo>::const_iterator m_directoriesCopiedIterator;

    CopyJob::CopyMode m_mode;
    bool m_asMethod; // See copyAs() method
    DestinationState destinationState;
    CopyJobState state;

    KIO::filesize_t m_freeSpace;

    KIO::filesize_t m_totalSize;
    KIO::filesize_t m_processedSize;
    KIO::filesize_t m_fileProcessedSize;
    // Sources the user chose not to move. Done, as far as the percentage goes, but not moved.
    int m_skippedFiles = 0;
    // Files the job is done with, not counting the one being copied.
    int m_processedFiles;
    // A file copy sub-job is running.
    bool m_fileInFlight = false;
    int m_processedDirs;
    // What the listing found and the copying has not got through yet, not what the job was given.
    QList<CopyInfo> filesToCopy;
    QList<CopyInfo> dirsToCopy;
    // List of dirs that will be copied then deleted when CopyMode is Move
    QList<QUrl> dirsToRemove;
    QList<QUrl> m_srcList;
    QList<QUrl> m_successSrcList; // Entries in m_srcList that have successfully been moved
    // A moved file whose source stays in place until the destination is flushed
    struct KeptSource {
        CopyInfo info;
        QUrl finalUrl;
    };
    QList<KeptSource> m_keptSources;
    bool m_flushStarted = false;
    // UDS_TARGET_URL of the global destination, when it is a local file and m_globalDest is not
    QUrl m_globalDestTarget;
    QList<QUrl>::const_iterator m_currentStatSrc;
    bool m_bCurrentSrcIsDir;
    bool m_bCurrentOperationIsLink;
    bool m_bSingleFileCopy;
    bool m_bOnlyRenames;
    QUrl m_dest;
    QUrl m_currentDest; // set during listing, used by slotEntries
    //
    QStringList m_skipList;
    QSet<QString> m_overwriteList;
    bool m_bAutoRenameFiles;
    bool m_bAutoRenameDirs;
    bool m_bAutoSkipFiles;
    bool m_bAutoSkipDirs;
    bool m_bOverwriteAllFiles;
    bool m_bOverwriteAllDirs;
    bool m_bOverwriteWhenOlder;

    bool m_autoSkipDirsWithInvalidChars = false;
    bool m_autoSkipFilesWithInvalidChars = false;
    bool m_autoReplaceInvalidChars = false;
    bool m_invalidCharsAnswerApplied = false; // to the whole of filesToCopy, see applyInvalidCharsAnswer()

    bool m_autoSkipFatSymlinks = false;

    // Runs of local files are copied by the batch command of the file worker. False once a batch
    // command failed or the worker did not answer it.
#ifdef Q_OS_WIN
    bool m_useBatchCopy = false; // the file worker has no batch command there
#else
    bool m_useBatchCopy = true;
#endif
    int m_batchCount = 0; // entries at the front of filesToCopy in the batch in flight
    QSet<int> m_batchReported; // batch indices the worker reported copied
    int m_batchInFlight = -1; // batch index being copied, -1 between files
    QSet<int> m_batchDeferred; // batch indices the worker deferred
    bool m_batchAnswered = false; // the worker sent its answer packet

    // Whether the destination takes batches, settled once per job.
    enum class BatchDestEligibility {
        Unknown,
        Eligible,
        NotEligible
    };
    BatchDestEligibility m_batchDestEligibility = BatchDestEligibility::Unknown;
    qint32 m_batchDestFlags = 0; // BatchCopyFlagReflink when the destination filesystem can reflink
    bool m_batchDestDisallowsMsdosChars = false; // FAT, exFAT or NTFS
    bool m_batchDestIsFat32 = false;

    // Runs of local files moved to the trash are trashed by the batch command of the trash worker.
    // False once the worker did not know that command.
    bool m_useBatchTrash = true;
    int m_batchTrashCount = 0; // files in the batch in flight
    int m_batchTrashDone = 0; // of those, the ones the worker reported trashed
    bool m_trashNextOneByOne = false; // the file a batch stopped at

    enum SkipType {
        // No skip dialog is involved
        NoSkipType = 0,
        // SkipDialog is asking about invalid chars in destination file/dir names
        SkipInvalidChars,
        // SkipDialog is asking about how to handle symlinks why copying to a
        // filesystem that doesn't support symlinks
        SkipFatSymlinks,
    };

    int m_conflictError;

    QTimer *m_reportTimer;
    QElapsedTimer m_speedMeasurementTimer;

    struct CopyProgressPoint {
        qint64 elapsedTime;
        KIO::filesize_t processedSize;
    };
    QQueue<CopyProgressPoint> m_speedMeasurementPoints;

    // The current src url being stat'ed or copied
    // During the stat phase, this is initially equal to *m_currentStatSrc but it can be resolved to a local file equivalent (#188903).
    QUrl m_currentSrcURL;
    QUrl m_currentDestURL;

    std::set<QString> m_parentDirs;
    bool m_ignoreSourcePermissions = false;

    void statCurrentSrc();
    void statNextSrc();

    // Those aren't slots but submethods for slotResult.
    void slotResultStating(KJob *job);
    void startListing(const QUrl &src);

    void slotResultCreatingDirs(KJob *job);
    void slotResultConflictCreatingDirs(KJob *job);
    void createNextDir();
    void processCreateNextDir(const QList<CopyInfo>::Iterator &it, int result);

    void slotResultCopyingFiles(KJob *job);
    void slotResultErrorCopyingFiles(KJob *job);
    void processFileRenameDialogResult(const QList<CopyInfo>::Iterator &it, RenameDialog_Result result, const QUrl &newUrl, const QDateTime &destmtime);

    //     KIO::Job* linkNextFile( const QUrl& uSource, const QUrl& uDest, bool overwrite );
    KIO::Job *linkNextFile(const QUrl &uSource, const QUrl &uDest, JobFlags flags);
    // MsDos filesystems don't allow certain characters in filenames, and VFAT and ExFAT
    // don't support symlinks, this method detects those conditions and tries to handle it
    bool handleMsdosFsQuirks(QList<CopyInfo>::Iterator it, KFileSystemType::Type fsType);
    void applyInvalidCharsAnswer();
    void copyNextFile();
    // Filesystem type of m_globalDest, determined once and cached (see m_globalDestFsType). Returns
    // KFileSystemType::Unknown for a non-local destination.
    KFileSystemType::Type globalDestFsType()
    {
        if (!m_globalDestFsType) {
            m_globalDestFsType = m_globalDest.isLocalFile() ? destinationFileSystemType(m_globalDest.toLocalFile()) : KFileSystemType::Unknown;
        }
        return *m_globalDestFsType;
    }
    bool tryBatchCopyFiles(); // true when a batch was sent
    bool batchDestinationEligible();
    // The files at the front of filesToCopy that one batch takes.
    struct BatchRun {
        int fileCount = 0;
        KIO::filesize_t bytes = 0; // the known sizes added up
    };
    BatchRun nextBatchRun() const;
    void slotBatchCopyData(const QByteArray &data);
    void batchAnswerReceived(const QList<qint32> &deferred);
    void batchProgressReceived(qint32 current, const QList<qint32> &done);
    void slotResultCopyingBatch(KJob *job);
    bool tryBatchTrash(); // true when a batch was sent
    void batchTrashedFileReceived(const QByteArray &data);
    void slotResultTrashingBatch(KJob *job);

    // False only when both sizes are known and bytes exceed the free space.
    bool mayFit(KIO::filesize_t bytes) const
    {
        return m_freeSpace == KIO::invalidFilesize || bytes == KIO::invalidFilesize || bytes <= m_freeSpace;
    }
    // Records a file that a batch copied, for undo and for the free space left.
    void recordFileCopied(const CopyInfo &ci)
    {
        m_successSrcList.append(ci.uSource);
        if (m_freeSpace != KIO::invalidFilesize && ci.size != KIO::invalidFilesize) {
            m_freeSpace -= ci.size;
        }
    }
    void processCopyNextFile(const QList<CopyInfo>::Iterator &it, int result, SkipType skipType);

    void slotResultDeletingDirs(KJob *job);
    void deleteNextDir();
    void sourceStated(const UDSEntry &entry, const QUrl &sourceUrl);
    // Removes a dir from the "dirsToRemove" list
    void skip(const QUrl &sourceURL, bool isDir);
    void dropFromByteTotal(KIO::filesize_t size);
    qulonglong sourcesNotReached() const;

    void slotResultRenaming(KJob *job);
    void directRenamingFailed(const QUrl &dest);
    void processDirectRenamingConflictResult(RenameDialog_Result result,
                                             bool srcIsDir,
                                             bool destIsDir,
                                             const QDateTime &mtimeSrc,
                                             const QDateTime &mtimeDest,
                                             const QUrl &dest,
                                             const QUrl &newUrl);

    void slotResultSettingDirAttributes(KJob *job);
    void setNextDirAttribute();
    QUrl flushFolder() const;
    bool needsFlush() const;
    KIO::SimpleJob *createFlushJob() const;
    bool startFlush();
    void flushDestination();
    void flushAfterKill();
    static void deleteKeptSourcesDetached(QList<KeptSource> sources, QList<QUrl> deleted = {});
    void finishWithError(KJob *job);
    void finishKeepingSources(KJob *job);
    void reportFileDone(const CopyInfo &info, const QUrl &finalUrl);
    void deleteKeptSources();
    void slotResultFlushing(KJob *job);
    void slotResultDeletingSources(KJob *job);

    void startRenameJob(const QUrl &workerUrl);
    void stopDirScanOfParent(const QUrl &url);
    bool shouldOverwriteDir(const QString &path) const;
    bool shouldOverwriteFile(const QString &path) const;
    bool shouldSkip(const QString &path) const;
    void skipSrc(bool isDir);
    void renameDirectory(const QList<CopyInfo>::iterator &it, const QUrl &newUrl);
    QUrl finalDestUrl(const QUrl &src, const QUrl &dest) const;

    void slotStart();
    void slotEntries(KIO::Job *, const KIO::UDSEntryList &list);
    void slotSubError(KIO::ListJob *job, KIO::ListJob *subJob);
    void addCopyInfoFromUDSEntry(const UDSEntry &entry, const QUrl &srcUrl, bool srcIsDir, const QUrl &currentDest);
    /*
     * Forward signal from subjob
     */
    void slotProcessedSize(KJob *, qulonglong data_size);
    /*
     * Forward signal from subjob
     * size the total size
     */
    void slotTotalSize(KJob *, qulonglong size);

    void slotReport();

    Q_DECLARE_PUBLIC(CopyJob)

    static inline CopyJob *newJob(const QList<QUrl> &src, const QUrl &dest, CopyJob::CopyMode mode, bool asMethod, JobFlags flags)
    {
        CopyJob *job = new CopyJob(*new CopyJobPrivate(src, dest, mode, asMethod));
        job->setUiDelegate(KIO::createDefaultJobUiDelegate());
        if (!(flags & HideProgressInfo)) {
            KIO::getJobTracker()->registerJob(job);
        }
        if (flags & KIO::Overwrite) {
            job->d_func()->m_bOverwriteAllDirs = true;
            job->d_func()->m_bOverwriteAllFiles = true;
        }
        return job;
    }
};

CopyJob::CopyJob(CopyJobPrivate &dd)
    : Job(dd)
{
    Q_D(CopyJob);
    setProperty("destUrl", d_func()->m_dest.toString());
    QTimer::singleShot(0, this, [d]() {
        d->slotStart();
    });
    qRegisterMetaType<KIO::UDSEntry>();
}

CopyJob::~CopyJob()
{
}

QList<QUrl> CopyJob::srcUrls() const
{
    return d_func()->m_srcList;
}

QUrl CopyJob::destUrl() const
{
    return d_func()->m_dest;
}

void CopyJobPrivate::slotStart()
{
    Q_Q(CopyJob);
    if (q->isSuspended()) {
        return;
    }

    q->startElapsedTimer();

    if (m_mode == CopyJob::CopyMode::Move) {
        for (const QUrl &url : std::as_const(m_srcList)) {
            if (m_dest.scheme() == url.scheme() && m_dest.host() == url.host()) {
                const QString srcPath = Utils::slashAppended(url.path());
                if (m_dest.path().startsWith(srcPath)) {
                    q->setError(KIO::ERR_CANNOT_MOVE_INTO_ITSELF);
                    q->emitResult();
                    return;
                }
            }
        }
    }

    if (m_mode == CopyJob::CopyMode::Link && m_globalDest.isLocalFile()) {
        const QString destPath = m_globalDest.toLocalFile();
        const auto destFs = KFileSystemType::fileSystemType(destPath);
        if (isFatFs(destFs)) {
            q->setError(ERR_SYMLINKS_NOT_SUPPORTED);
            const QString errText = destPath + QLatin1String(" [") + KFileSystemType::fileSystemName(destFs) + QLatin1Char(']');
            q->setErrorText(errText);
            q->emitResult();
            return;
        }
    }

    /*
       We call the functions directly instead of using signals.
       Calling a function via a signal takes approx. 65 times the time
       compared to calling it directly (at least on my machine). aleXXX
    */
    m_reportTimer = new QTimer(q);

    q->connect(m_reportTimer, &QTimer::timeout, q, [this]() {
        slotReport();
    });
    m_reportTimer->start(s_reportTimeout);

    // Stat the dest
    state = STATE_STATING;
    const QUrl dest = m_asMethod ? m_dest.adjusted(QUrl::RemoveFilename) : m_dest;
    // We need isDir() and UDS_LOCAL_PATH (for workers who set it). Let's assume the latter is part of StatBasic too.
    KIO::Job *job = KIO::stat(dest, StatJob::DestinationSide, KIO::StatBasic | KIO::StatResolveSymlink, KIO::HideProgressInfo);
    qCDebug(KIO_COPYJOB_DEBUG) << "CopyJob: stating the dest" << dest;
    q->addSubjob(job);
}

// For unit test purposes
KIOCORE_EXPORT bool kio_resolve_local_urls = true;

void CopyJobPrivate::slotResultStating(KJob *job)
{
    Q_Q(CopyJob);
    qCDebug(KIO_COPYJOB_DEBUG);
    // Was there an error while stating the src ?
    if (job->error() && destinationState != DEST_NOT_STATED) {
        const QUrl srcurl = static_cast<SimpleJob *>(job)->url();
        if (!srcurl.isLocalFile()) {
            // Probably : src doesn't exist. Well, over some protocols (e.g. FTP)
            // this info isn't really reliable (thanks to MS FTP servers).
            // We'll assume a file, and try to download anyway.
            qCDebug(KIO_COPYJOB_DEBUG) << "Error while stating source. Activating hack";
            q->removeSubjob(job);
            Q_ASSERT(!q->hasSubjobs()); // We should have only one job at a time ...
            struct CopyInfo info;
            info.size = KIO::invalidFilesize;
            info.uSource = srcurl;
            info.uDest = m_dest;
            // Append filename or dirname to destination URL, if allowed
            if (destinationState == DEST_IS_DIR && !m_asMethod) {
                const QString fileName = srcurl.scheme() == QLatin1String("data") ? QStringLiteral("data") : srcurl.fileName(); // #379093
                info.uDest = addPathToUrl(info.uDest, fileName);
            }

            filesToCopy.append(info);
            statNextSrc();
            return;
        }
        // Local file. If stat fails, the file definitely doesn't exist.
        // yes, q->Job::, because we don't want to call our override
        q->Job::slotResult(job); // will set the error and emit result(this)
        return;
    }

    // Keep copy of the stat result
    auto statJob = static_cast<StatJob *>(job);
    const UDSEntry entry = statJob->statResult();

    if (destinationState == DEST_NOT_STATED) {
        const bool isGlobalDest = m_dest == m_globalDest;

        // we were stating the dest
        if (job->error()) {
            destinationState = DEST_DOESNT_EXIST;
            qCDebug(KIO_COPYJOB_DEBUG) << "dest does not exist";
        } else {
            const bool isDir = entry.isDir();

            const int permissions = entry.numberValue(KIO::UDSEntry::UDS_ACCESS, -1);
            // Skip check if we have no definite permissions set (BUG: 510567)
            if (permissions != -1) {
                // Check for writability, before spending time stat'ing everything (#141564).
                // This assumes all KIO workers set permissions correctly...
                const bool isWritable = (permissions & S_IWUSR);
                if (!isWritable) {
                    const QUrl dest = m_asMethod ? m_dest.adjusted(QUrl::RemoveFilename) : m_dest;
                    q->setError(ERR_WRITE_ACCESS_DENIED);
                    q->setErrorText(dest.toDisplayString(QUrl::PreferLocalFile));
                    q->emitResult();
                    return;
                }
            }

            // Treat symlinks to dirs as dirs here, so no test on isLink
            destinationState = isDir ? DEST_IS_DIR : DEST_IS_FILE;
            qCDebug(KIO_COPYJOB_DEBUG) << "dest is dir:" << isDir;

            if (isGlobalDest) {
                m_globalDestinationState = destinationState;
            }

            const QString sLocalPath = entry.stringValue(KIO::UDSEntry::UDS_LOCAL_PATH);
            if (!sLocalPath.isEmpty() && kio_resolve_local_urls && statJob->url().scheme() != QStringLiteral("trash")) {
                const QString fileName = m_dest.fileName();
                m_dest = QUrl::fromLocalFile(sLocalPath);
                if (m_asMethod) {
                    m_dest = addPathToUrl(m_dest, fileName);
                }
                qCDebug(KIO_COPYJOB_DEBUG) << "Setting m_dest to the local path:" << sLocalPath;
                if (isGlobalDest) {
                    m_globalDest = m_dest;
                }
            }

            const QUrl target(entry.stringValue(KIO::UDSEntry::UDS_TARGET_URL));
            if (isGlobalDest && !m_globalDest.isLocalFile() && target.isLocalFile()) {
                m_globalDestTarget = m_asMethod ? addPathToUrl(target, m_dest.fileName()) : target;
            }
        }

        q->removeSubjob(job);
        Q_ASSERT(!q->hasSubjobs());

        // In copy-as mode, we want to check the directory to which we're
        // copying. The target file or directory does not exist yet, which
        // might confuse FileSystemFreeSpaceJob.
        const QUrl existingDest = m_asMethod ? m_dest.adjusted(QUrl::RemoveFilename) : m_dest;
        KIO::FileSystemFreeSpaceJob *spaceJob = KIO::fileSystemFreeSpace(existingDest);
        q->connect(spaceJob, &KJob::result, q, [this, existingDest, spaceJob]() {
            if (!spaceJob->error()) {
                m_freeSpace = spaceJob->availableSize();
            } else {
                qCDebug(KIO_COPYJOB_DEBUG) << "Couldn't determine free space information for" << existingDest;
            }
            // After knowing what the dest is, we can start stat'ing the first src.
            statCurrentSrc();
        });
        return;
    } else {
        sourceStated(entry, static_cast<SimpleJob *>(job)->url());
        q->removeSubjob(job);
    }
}

void CopyJobPrivate::sourceStated(const UDSEntry &entry, const QUrl &sourceUrl)
{
    const QString sLocalPath = sourceUrl.scheme() != QStringLiteral("trash") ? entry.stringValue(KIO::UDSEntry::UDS_LOCAL_PATH) : QString();
    const bool isDir = entry.isDir();

    // We were stating the current source URL
    // Is it a file or a dir ?

    // There 6 cases, and all end up calling addCopyInfoFromUDSEntry first :
    // 1 - src is a dir, destination is a directory,
    // slotEntries will append the source-dir-name to the destination
    // 2 - src is a dir, destination is a file -- will offer to overwrite, later on.
    // 3 - src is a dir, destination doesn't exist, then it's the destination dirname,
    // so slotEntries will use it as destination.

    // 4 - src is a file, destination is a directory,
    // slotEntries will append the filename to the destination.
    // 5 - src is a file, destination is a file, m_dest is the exact destination name
    // 6 - src is a file, destination doesn't exist, m_dest is the exact destination name

    QUrl srcurl;
    if (!sLocalPath.isEmpty() && destinationState != DEST_DOESNT_EXIST) {
        qCDebug(KIO_COPYJOB_DEBUG) << "Using sLocalPath. destinationState=" << destinationState;
        // Prefer the local path -- but only if we were able to stat() the dest.
        // Otherwise, renaming a desktop:/ url would copy from src=file to dest=desktop (#218719)
        srcurl = QUrl::fromLocalFile(sLocalPath);
    } else {
        srcurl = sourceUrl;
    }
    addCopyInfoFromUDSEntry(entry, srcurl, false, m_dest);

    m_currentDest = m_dest;
    m_bCurrentSrcIsDir = false;

    if (isDir //
        && !entry.isLink() // treat symlinks as files (no recursion)
        && m_mode != CopyJob::Link) { // No recursion in Link mode either.
        qCDebug(KIO_COPYJOB_DEBUG) << "Source is a directory";

        if (srcurl.isLocalFile()) {
            const QString parentDir = srcurl.adjusted(QUrl::StripTrailingSlash).toLocalFile();
            m_parentDirs.insert(parentDir);
        }

        m_bCurrentSrcIsDir = true; // used by slotEntries
        if (destinationState == DEST_IS_DIR) { // (case 1)
            if (!m_asMethod) {
                // Use <desturl>/<directory_copied> as destination, from now on
                QString directory = srcurl.fileName();
                const QString sName = entry.stringValue(KIO::UDSEntry::UDS_NAME);
                KProtocolInfo::FileNameUsedForCopying fnu = KProtocolManager::fileNameUsedForCopying(srcurl);
                if (fnu == KProtocolInfo::Name) {
                    if (!sName.isEmpty()) {
                        directory = sName;
                    }
                } else if (fnu == KProtocolInfo::DisplayName) {
                    const QString dispName = entry.stringValue(KIO::UDSEntry::UDS_DISPLAY_NAME);
                    if (!dispName.isEmpty()) {
                        directory = dispName;
                    } else if (!sName.isEmpty()) {
                        directory = sName;
                    }
                }
                m_currentDest = addPathToUrl(m_currentDest, directory);
            }
        } else { // (case 3)
            // otherwise dest is new name for toplevel dir
            // so the destination exists, in fact, from now on.
            // (This even works with other src urls in the list, since the
            //  dir has effectively been created)
            destinationState = DEST_IS_DIR;
            if (m_dest == m_globalDest) {
                m_globalDestinationState = destinationState;
            }
        }

        startListing(srcurl);
    } else {
        qCDebug(KIO_COPYJOB_DEBUG) << "Source is a file (or a symlink), or we are linking -> no recursive listing";

        if (srcurl.isLocalFile()) {
            const QString parentDir = srcurl.adjusted(QUrl::RemoveFilename | QUrl::StripTrailingSlash).path();
            m_parentDirs.insert(parentDir);
        }

        statNextSrc();
    }
}

bool CopyJob::doKill()
{
    Q_D(CopyJob);
    // Keep the flush-destination metadata of a batch before the kill drops the subjob.
    if (d->state == STATE_COPYING_FILES_BATCH && !subjobs().isEmpty()) {
        if (auto *batch = qobject_cast<KIO::Job *>(subjobs().constFirst())) {
            d->m_incomingMetaData += batch->metaData();
        }
    }
    if (!Job::doKill()) {
        return false;
    }
    d->flushAfterKill();
    return true;
}

bool CopyJob::doSuspend()
{
    Q_D(CopyJob);
    d->slotReport();
    return Job::doSuspend();
}

bool CopyJob::doResume()
{
    Q_D(CopyJob);
    switch (d->state) {
    case STATE_INITIAL:
        QTimer::singleShot(0, this, [d]() {
            d->slotStart();
        });
        break;
    default:
        // not implemented
        break;
    }
    return Job::doResume();
}

void CopyJobPrivate::slotReport()
{
    Q_Q(CopyJob);
    if (q->isSuspended()) {
        return;
    }

    // If showProgressInfo was set, progressId() is > 0.
    switch (state) {
    case STATE_RENAMING:
    case STATE_TRASHING_BATCH: {
        if (m_bURLDirty) {
            m_bURLDirty = false;
            Q_ASSERT(m_mode == CopyJob::Move);
            emitMoving(q, m_currentSrcURL, m_currentDestURL);
            Q_EMIT q->moving(q, m_currentSrcURL, m_currentDestURL);
        }
        // "N" files renamed shouldn't include skipped files
        q->setProcessedAmount(KJob::Files, m_processedFiles);
        // Every file this job will handle: the ones it is done with, the ones a listing queued, and
        // one for each source it has not reached, since a move which renames them all lists nothing.
        const qulonglong handledFiles = m_processedFiles + m_skippedFiles;
        q->setTotalAmount(KJob::Files, handledFiles + filesToCopy.count() + sourcesNotReached());
        // Published here as well as by the listing branch, which runs on a timer a short move never
        // reaches, leaving the copying to measure itself in bytes against a total of zero.
        q->setTotalAmount(KJob::Bytes, m_totalSize);
        // % value should include skipped files, unlike the count above
        q->emitPercent(handledFiles, q->totalAmount(KJob::Files));
        break;
    }

    case STATE_COPYING_FILES:
    case STATE_COPYING_FILES_BATCH: {
        const bool bytesTotalUnknown = (m_totalSize == 0);
        const bool noByteProgress = ((m_processedSize + m_fileProcessedSize) == 0);
        // Files a batch reported copied count before the batch ends.
        const qulonglong filesDone = m_processedFiles + m_batchReported.size();
        const qulonglong handledFiles = filesDone + m_skippedFiles;
        const bool countInFiles = (bytesTotalUnknown || noByteProgress) && (handledFiles + filesToCopy.count()) > 0;

        // The file being copied counts, whether this job or a batch copies it.
        const bool fileInProgress = m_fileInFlight || m_batchInFlight >= 0;
        q->setProcessedAmount(KJob::Files, filesDone + (fileInProgress ? 1 : 0));
        q->setProcessedAmount(KJob::Bytes, m_processedSize + m_fileProcessedSize);
        if (countInFiles) {
            // A file the user skipped is one the job is done with, as in the renaming branch above.
            // A file still being copied is not. The progress unit stays on bytes, so this is the
            // only percentage the job sends.
            q->emitPercent(handledFiles, q->totalAmount(KJob::Files));
        }
        if (m_bURLDirty) {
            // Only emit urls when they changed. This saves time, and fixes #66281
            m_bURLDirty = false;
            if (m_mode == CopyJob::Move) {
                emitMoving(q, m_currentSrcURL, m_currentDestURL);
                Q_EMIT q->moving(q, m_currentSrcURL, m_currentDestURL);
            } else if (m_mode == CopyJob::Link) {
                emitCopying(q, m_currentSrcURL, m_currentDestURL); // we don't have a delegate->linking
                Q_EMIT q->linking(q, m_currentSrcURL.path(), m_currentDestURL);
            } else {
                emitCopying(q, m_currentSrcURL, m_currentDestURL);
                Q_EMIT q->copying(q, m_currentSrcURL, m_currentDestURL);
            }
        }
        break;
    }

    case STATE_DELETING_SOURCES:
        // The sources of a move to a removable device are deleted one by one after the flush.
        if (m_bURLDirty && !m_keptSources.isEmpty()) {
            m_bURLDirty = false;
            emitDeleting(q, m_keptSources.constFirst().info.uSource);
        }
        break;

    case STATE_CREATING_DIRS:
        q->setProcessedAmount(KJob::Directories, m_processedDirs);
        if (m_bURLDirty) {
            m_bURLDirty = false;
            Q_EMIT q->creatingDir(q, m_currentDestURL);
            emitCreatingDir(q, m_currentDestURL);
        }
        break;

    case STATE_STATING:
    case STATE_LISTING:
        if (m_bURLDirty) {
            m_bURLDirty = false;
            if (m_mode == CopyJob::Move) {
                emitMoving(q, m_currentSrcURL, m_currentDestURL);
            } else {
                emitCopying(q, m_currentSrcURL, m_currentDestURL);
            }
        }
        q->setProgressUnit(KJob::Bytes);
        q->setTotalAmount(KJob::Bytes, m_totalSize);
        q->setTotalAmount(KJob::Files, m_processedFiles + m_skippedFiles + filesToCopy.count());
        q->setTotalAmount(KJob::Directories, dirsToCopy.count());
        break;

    default:
        break;
    }
}

void CopyJobPrivate::slotEntries(KIO::Job *job, const UDSEntryList &list)
{
    // Q_Q(CopyJob);
    UDSEntryList::ConstIterator it = list.constBegin();
    UDSEntryList::ConstIterator end = list.constEnd();
    for (; it != end; ++it) {
        const UDSEntry &entry = *it;
        addCopyInfoFromUDSEntry(entry, static_cast<SimpleJob *>(job)->url(), m_bCurrentSrcIsDir, m_currentDest);
    }
}

void CopyJobPrivate::slotSubError(ListJob *job, ListJob *subJob)
{
    const QUrl &url = subJob->url();
    qCWarning(KIO_CORE) << url << subJob->errorString();

    Q_Q(CopyJob);

    Q_EMIT q->warning(job, subJob->errorString());
    skip(url, true);
}

static QDateTime modificationTime(const UDSEntry &entry)
{
    QDateTime mtime;
    const auto modificationTime = entry.numberValue(KIO::UDSEntry::UDS_MODIFICATION_TIME, -1);
    if (modificationTime != -1) {
        mtime = QDateTime::fromSecsSinceEpoch(modificationTime, QTimeZone::UTC);
    }
    const auto modificationTimeNsOffset = entry.numberValue(KIO::UDSEntry::UDS_MODIFICATION_TIME_NS_OFFSET, -1);
    if (modificationTimeNsOffset != -1) {
        mtime = mtime.addMSecs(modificationTimeNsOffset / 1000000);
    }
    return mtime;
}

// Whether a kept source differs in mtime or size from the file that was copied.
static bool sourceChangedSinceCopy(const CopyInfo &info, const UDSEntry &entry)
{
    const QDateTime mtime = modificationTime(entry);
    const KIO::filesize_t size = entry.numberValue(KIO::UDSEntry::UDS_SIZE, KIO::invalidFilesize);
    const bool mtimeChanged = info.mtime.isValid() && mtime.isValid() && mtime != info.mtime;
    const bool sizeChanged = info.size != KIO::invalidFilesize && size != KIO::invalidFilesize && size != info.size;
    return mtimeChanged || sizeChanged;
}

static KIO::StatJob *statKeptSource(const QUrl &url)
{
    return KIO::stat(url, KIO::StatJob::SourceSide, KIO::StatBasic | KIO::StatTime | KIO::StatResolveSymlink, KIO::HideProgressInfo);
}

void CopyJobPrivate::addCopyInfoFromUDSEntry(const UDSEntry &entry, const QUrl &srcUrl, bool srcIsDir, const QUrl &currentDest)
{
    struct CopyInfo info;
    info.permissions = entry.numberValue(KIO::UDSEntry::UDS_ACCESS, -1);
    info.gid = entry.numberValue(KIO::UDSEntry::UDS_LOCAL_GROUP_ID, -1);
    info.uid = entry.numberValue(KIO::UDSEntry::UDS_LOCAL_USER_ID, -1);
    info.mtime = modificationTime(entry);
    info.ctime = QDateTime::fromSecsSinceEpoch(entry.numberValue(KIO::UDSEntry::UDS_CREATION_TIME, -1), QTimeZone::UTC);
    const auto creationTimeNsOffset = entry.numberValue(KIO::UDSEntry::UDS_CREATION_TIME_NS_OFFSET, -1);
    if (creationTimeNsOffset != -1) {
        info.ctime = info.ctime.addMSecs(creationTimeNsOffset / 1000000);
    }
    info.size = static_cast<KIO::filesize_t>(entry.numberValue(KIO::UDSEntry::UDS_SIZE, -1));
    const bool isDir = entry.isDir();
    info.isRegularFile = Utils::isRegFileMask(static_cast<mode_t>(entry.numberValue(KIO::UDSEntry::UDS_FILE_TYPE, 0)));

    if (!isDir && info.size != KIO::invalidFilesize) {
        m_totalSize += info.size;
    }

    // recursive listing, displayName can be a/b/c/d
    const QString fileName = entry.stringValue(KIO::UDSEntry::UDS_NAME);
    const QString urlStr = entry.stringValue(KIO::UDSEntry::UDS_URL);
    QUrl url;
    if (!urlStr.isEmpty()) {
        url = QUrl(urlStr);
    }
    QString localPath = srcUrl.scheme() != QStringLiteral("trash") ? entry.stringValue(KIO::UDSEntry::UDS_LOCAL_PATH) : QString();
    info.linkDest = entry.stringValue(KIO::UDSEntry::UDS_LINK_DEST);

    if (fileName != QLatin1String("..") && fileName != QLatin1String(".")) {
        const bool hasCustomURL = !url.isEmpty() || !localPath.isEmpty();
        if (!hasCustomURL) {
            // Make URL from displayName
            url = srcUrl;
            if (srcIsDir) { // Only if src is a directory. Otherwise uSource is fine as is
                qCDebug(KIO_COPYJOB_DEBUG) << "adding path" << fileName;
                url = addPathToUrl(url, fileName);
            }
        }
        qCDebug(KIO_COPYJOB_DEBUG) << "fileName=" << fileName << "url=" << url;
        if (!localPath.isEmpty() && kio_resolve_local_urls && destinationState != DEST_DOESNT_EXIST) {
            url = QUrl::fromLocalFile(localPath);
        }

        info.uSource = url;
        info.uDest = currentDest;
        qCDebug(KIO_COPYJOB_DEBUG) << "uSource=" << info.uSource << "uDest(1)=" << info.uDest;
        // Append filename or dirname to destination URL, if allowed
        if (destinationState == DEST_IS_DIR &&
            // "copy/move as <foo>" means 'foo' is the dest for the base srcurl
            // (passed here during stating) but not its children (during listing)
            (!(m_asMethod && state == STATE_STATING))) {
            QString destFileName;
            KProtocolInfo::FileNameUsedForCopying fnu = KProtocolManager::fileNameUsedForCopying(url);
            if (hasCustomURL && fnu == KProtocolInfo::FromUrl) {
                // destFileName = url.fileName(); // Doesn't work for recursive listing
                // Count the number of prefixes used by the recursive listjob
                int numberOfSlashes = fileName.count(QLatin1Char('/')); // don't make this a find()!
                QString path = url.path();
                int pos = 0;
                for (int n = 0; n < numberOfSlashes + 1; ++n) {
                    pos = path.lastIndexOf(QLatin1Char('/'), pos - 1);
                    if (pos == -1) { // error
                        qCWarning(KIO_CORE) << "KIO worker bug: not enough slashes in UDS_URL" << path << "- looking for" << numberOfSlashes << "slashes";
                        break;
                    }
                }
                if (pos >= 0) {
                    destFileName = path.mid(pos + 1);
                }

            } else if (fnu == KProtocolInfo::Name) { // destination filename taken from UDS_NAME
                destFileName = fileName;
            } else { // from display name (with fallback to name)
                const QString displayName = entry.stringValue(KIO::UDSEntry::UDS_DISPLAY_NAME);
                destFileName = displayName.isEmpty() ? fileName : displayName;
            }

            // Here we _really_ have to add some filename to the dest.
            // Otherwise, we end up with e.g. dest=..../Desktop/ itself.
            // (This can happen when dropping a link to a webpage with no path)
            if (destFileName.isEmpty()) {
                destFileName = KIO::encodeFileName(info.uSource.toDisplayString());
            }

            qCDebug(KIO_COPYJOB_DEBUG) << " adding destFileName=" << destFileName;
            info.uDest = addPathToUrl(info.uDest, destFileName);
        }
        qCDebug(KIO_COPYJOB_DEBUG) << " uDest(2)=" << info.uDest;
        qCDebug(KIO_COPYJOB_DEBUG) << " " << info.uSource << "->" << info.uDest;
        if (info.linkDest.isEmpty() && isDir && m_mode != CopyJob::Link) { // Dir
            dirsToCopy.append(info); // Directories
            if (m_mode == CopyJob::Move) {
                dirsToRemove.append(info.uSource);
            }
        } else {
            filesToCopy.append(info); // Files and any symlinks
        }
    }
}

// Adjust for kio_trash choosing its own dest url...
QUrl CopyJobPrivate::finalDestUrl(const QUrl &src, const QUrl &dest) const
{
    Q_Q(const CopyJob);
    if (dest.scheme() == QLatin1String("trash")) {
        const QMap<QString, QString> &metaData = q->metaData();
        QMap<QString, QString>::ConstIterator it = metaData.find(QLatin1String("trashURL-") + src.path());
        if (it != metaData.constEnd()) {
            qCDebug(KIO_COPYJOB_DEBUG) << "finalDestUrl=" << it.value();
            return QUrl(it.value());
        }
    }
    return dest;
}

void CopyJobPrivate::skipSrc(bool isDir)
{
    m_dest = m_globalDest;
    destinationState = m_globalDestinationState;
    skip(*m_currentStatSrc, isDir);
    ++m_currentStatSrc;
    statCurrentSrc();
}

void CopyJobPrivate::statNextSrc()
{
    /* Revert to the global destination, the one that applies to all source urls.
     * Imagine you copy the items a b and c into /d, but /d/b exists so the user uses "Rename" to put it in /foo/b instead.
     * d->m_dest is /foo/b for b, but we have to revert to /d for item c and following.
     */
    m_dest = m_globalDest;
    qCDebug(KIO_COPYJOB_DEBUG) << "Setting m_dest to" << m_dest;
    destinationState = m_globalDestinationState;
    ++m_currentStatSrc;
    statCurrentSrc();
}

void CopyJobPrivate::statCurrentSrc()
{
    Q_Q(CopyJob);
    if (m_currentStatSrc != m_srcList.constEnd()) {
        if (tryBatchTrash()) {
            return;
        }
        m_currentSrcURL = (*m_currentStatSrc);
        m_bURLDirty = true;
        m_ignoreSourcePermissions = !KProtocolManager::supportsListing(m_currentSrcURL) || m_currentSrcURL.scheme() == QLatin1String("trash");

        if (m_mode == CopyJob::Link) {
            // Skip the "stating the source" stage, we don't need it for linking
            m_currentDest = m_dest;
            struct CopyInfo info;
            info.permissions = -1;
            info.size = KIO::invalidFilesize;
            info.uSource = m_currentSrcURL;
            info.uDest = m_currentDest;
            // Append filename or dirname to destination URL, if allowed
            if (destinationState == DEST_IS_DIR && !m_asMethod) {
                if (compareUrls(m_currentSrcURL, info.uDest)) {
                    // This is the case of creating a real symlink
                    info.uDest = addPathToUrl(info.uDest, m_currentSrcURL.fileName());
                } else {
                    // Different protocols, we'll create a .desktop file
                    // We have to change the extension anyway, so while we're at it,
                    // name the file like the URL
                    QByteArray encodedFilename = QFile::encodeName(m_currentSrcURL.toDisplayString());
                    const int truncatePos = NAME_MAX - (info.uDest.toDisplayString().length() + 8); // length(.desktop) = 8
                    if (truncatePos > 0) {
                        encodedFilename.truncate(truncatePos);
                    }
                    const QString decodedFilename = QFile::decodeName(encodedFilename);
                    info.uDest = addPathToUrl(info.uDest, KIO::encodeFileName(decodedFilename) + QLatin1String(".desktop"));
                }
            }
            filesToCopy.append(info); // Files and any symlinks
            statNextSrc(); // we could use a loop instead of a recursive call :)
            return;
        }

        // Let's see if we can skip stat'ing, for the case where a directory view has the info already
        KIO::UDSEntry entry;
        const KFileItem cachedItem = KCoreDirLister::cachedItemForUrl(m_currentSrcURL);
        if (!cachedItem.isNull()) {
            entry = cachedItem.entry();
            if (destinationState != DEST_DOESNT_EXIST
                && m_currentSrcURL.scheme() != QStringLiteral("trash")) { // only resolve src if we could resolve dest (#218719)

                m_currentSrcURL = cachedItem.mostLocalUrl(); // #183585
            }
        }

        // Don't go renaming right away if we need a stat() to find out the destination filename
        const bool needStat =
            KProtocolManager::fileNameUsedForCopying(m_currentSrcURL) == KProtocolInfo::FromUrl || destinationState != DEST_IS_DIR || m_asMethod;
        if (m_mode == CopyJob::Move && needStat) {
            // If moving, before going for the full stat+[list+]copy+del thing, try to rename
            // The logic is pretty similar to FileCopyJobPrivate::slotStart()
            if (compareUrls(m_currentSrcURL, m_dest)) {
                startRenameJob(m_currentSrcURL);
                return;
            } else if (m_currentSrcURL.isLocalFile() && KProtocolManager::canRenameFromFile(m_dest)) {
                startRenameJob(m_dest);
                return;
            } else if (m_dest.isLocalFile() && KProtocolManager::canRenameToFile(m_currentSrcURL)) {
                startRenameJob(m_currentSrcURL);
                return;
            }
        }

        // if the source file system doesn't support deleting, we do not even stat
        if (m_mode == CopyJob::Move && !KProtocolManager::supportsDeleting(m_currentSrcURL)) {
            QPointer<CopyJob> that = q;
            Q_EMIT q->warning(q, buildErrorString(ERR_CANNOT_DELETE, m_currentSrcURL.toDisplayString()));
            if (that) {
                statNextSrc(); // we could use a loop instead of a recursive call :)
            }
            return;
        }

        m_bOnlyRenames = false;

        // Testing for entry.count()>0 here is not good enough; KFileItem inserts
        // entries for UDS_USER and UDS_GROUP even on initially empty UDSEntries (#192185)
        // The root item of a listing is named ".", which cannot name the copy, so that source is stated.
        if (entry.contains(KIO::UDSEntry::UDS_NAME) && entry.stringValue(KIO::UDSEntry::UDS_NAME) != QLatin1String(".")) {
            qCDebug(KIO_COPYJOB_DEBUG) << "fast path! found info about" << m_currentSrcURL << "in KCoreDirLister";
            // sourceStated(entry, m_currentSrcURL); // don't recurse, see #319747, use queued invokeMethod instead
            auto srcStatedFunc = [this, entry]() {
                sourceStated(entry, m_currentSrcURL);
            };
            QMetaObject::invokeMethod(q, srcStatedFunc, Qt::QueuedConnection);
            return;
        }

        // Stat the next src url
        Job *job = KIO::stat(m_currentSrcURL, KIO::HideProgressInfo);
        qCDebug(KIO_COPYJOB_DEBUG) << "KIO::stat on" << m_currentSrcURL;
        state = STATE_STATING;
        q->addSubjob(job);
        m_currentDestURL = m_dest;
        m_bURLDirty = true;
    } else {
        // Finished the stat'ing phase
        // First make sure that the totals were correctly emitted
        m_bURLDirty = true;
        slotReport();

        qCDebug(KIO_COPYJOB_DEBUG) << "Stating finished. To copy:" << m_totalSize << ", available:" << m_freeSpace;

        if (m_totalSize > m_freeSpace && m_freeSpace != static_cast<KIO::filesize_t>(-1)) {
            q->setError(ERR_DISK_FULL);
            q->setErrorText(m_currentSrcURL.toDisplayString());
            q->emitResult();
            return;
        }

        // Check if we are copying a single file
        m_bSingleFileCopy = (filesToCopy.count() == 1 && dirsToCopy.isEmpty());
        // Then start copying things
        state = STATE_CREATING_DIRS;
        createNextDir();
    }
}

void CopyJobPrivate::stopDirScanOfParent(const QUrl &url)
{
    // Silence KDirWatch notifications, otherwise performance is horrible
    if (url.isLocalFile()) {
        const QString parentDir = url.adjusted(QUrl::RemoveFilename).path();
        const auto [it, isInserted] = m_parentDirs.insert(parentDir);
        if (isInserted) {
            KDirWatch::self()->stopDirScan(parentDir);
        }
    }
}

bool CopyJobPrivate::tryBatchTrash()
{
    Q_Q(CopyJob);
    if (std::exchange(m_trashNextOneByOne, false)) {
        return false;
    }
    if (!m_useBatchTrash || m_mode != CopyJob::Move || m_globalDest.scheme() != QLatin1String("trash") || destinationState != DEST_IS_DIR || m_asMethod) {
        return false;
    }
    QStringList paths;
    for (auto it = m_currentStatSrc; it != m_srcList.constEnd() && it->isLocalFile() && paths.size() < KIO::BatchTrashMaxFiles; ++it) {
        paths.append(it->toLocalFile());
    }
    if (paths.size() < 2) {
        return false;
    }
    for (auto it = m_currentStatSrc; it != m_currentStatSrc + paths.size(); ++it) {
        stopDirScanOfParent(*it);
    }

    auto *job = new KIO::SpecialJob(m_globalDest, KIO::writeBatchTrashRequest(paths));
    job->setParentJob(q);
    m_batchTrashCount = paths.size();
    m_batchTrashDone = 0;
    m_bOnlyRenames = false;
    if (state != STATE_RENAMING && state != STATE_TRASHING_BATCH) { // as in startRenameJob
        q->setTotalAmount(KJob::Files, m_srcList.count());
    }
    state = STATE_TRASHING_BATCH;
#ifdef BUILD_TESTING
    ++s_batchTrashCommandsSent;
#endif

    q->addSubjob(job);
    q->connect(job, &KIO::TransferJob::data, q, [this](KJob *, const QByteArray &data) {
        batchTrashedFileReceived(data);
    });
    return true;
}

void CopyJobPrivate::batchTrashedFileReceived(const QByteArray &data)
{
    Q_Q(CopyJob);
    const auto file = KIO::readBatchTrashedFile(data);
    // The worker trashes the files in order, from the current source on. Anything else is dropped.
    if (!file || file->index != m_batchTrashDone || m_batchTrashDone >= m_batchTrashCount) {
        return;
    }
    ++m_batchTrashDone;
    ++m_processedFiles;
    m_currentSrcURL = *m_currentStatSrc;
    m_currentDestURL = file->trashUrl;
    m_bURLDirty = true;
    // As after a rename, so FileUndoManager can undo it
    Q_EMIT q->copyingDone(q, m_currentSrcURL, m_currentDestURL, QDateTime(), false /*srcIsDir, unknown*/, true);
    m_successSrcList.append(m_currentSrcURL);
    ++m_currentStatSrc;
}

void CopyJobPrivate::slotResultTrashingBatch(KJob *job)
{
    Q_Q(CopyJob);
    if (job->error() == ERR_USER_CANCELED) {
        q->Job::slotResult(job); // ends the whole job
        return;
    }
    if (auto *kiojob = qobject_cast<KIO::Job *>(job)) {
        m_incomingMetaData += kiojob->metaData();
    }
    // A worker without the batch command fails it, having trashed nothing.
    if (job->error() == ERR_UNSUPPORTED_ACTION) {
        m_useBatchTrash = false;
    }
    // The file the worker stopped at goes one by one, to fail or ask as it would without the batch.
    m_trashNextOneByOne = m_batchTrashDone < m_batchTrashCount;
    m_batchTrashCount = 0;
    q->removeSubjob(job);
    Q_ASSERT(!q->hasSubjobs());
    statCurrentSrc();
}

void CopyJobPrivate::startRenameJob(const QUrl &workerUrl)
{
    Q_Q(CopyJob);

    stopDirScanOfParent(m_currentSrcURL);

    QUrl dest = m_dest;
    // Append filename or dirname to destination URL, if allowed
    if (destinationState == DEST_IS_DIR && !m_asMethod) {
        dest = addPathToUrl(dest, m_currentSrcURL.fileName());
    }
    m_currentDestURL = dest;
    qCDebug(KIO_COPYJOB_DEBUG) << m_currentSrcURL << "->" << dest << "trying direct rename first";
    if (state != STATE_RENAMING) {
        q->setTotalAmount(KJob::Files, m_srcList.count());
    }
    state = STATE_RENAMING;

    struct CopyInfo info;
    info.permissions = -1;
    info.size = KIO::invalidFilesize;
    info.uSource = m_currentSrcURL;
    info.uDest = dest;

    KIO_ARGS << m_currentSrcURL << dest << (qint8) false /*no overwrite*/;
    SimpleJob *newJob = SimpleJobPrivate::newJobNoUi(workerUrl, CMD_RENAME, packedArgs);
    newJob->setParentJob(q);
    q->addSubjob(newJob);
    if (m_currentSrcURL.adjusted(QUrl::RemoveFilename) != dest.adjusted(QUrl::RemoveFilename)) { // For the user, moving isn't renaming. Only renaming is.
        m_bOnlyRenames = false;
    }
}

void CopyJobPrivate::startListing(const QUrl &src)
{
    Q_Q(CopyJob);
    state = STATE_LISTING;
    m_bURLDirty = true;
    ListJob *newjob = listRecursive(src, KIO::HideProgressInfo);
    newjob->setUnrestricted(true);
    q->connect(newjob, &ListJob::entries, q, [this](KIO::Job *job, const KIO::UDSEntryList &list) {
        slotEntries(job, list);
    });
    q->connect(newjob, &ListJob::subError, q, [this](KIO::ListJob *job, KIO::ListJob *subJob) {
        slotSubError(job, subJob);
    });
    q->addSubjob(newjob);
}

// A source is at least one file, which is all a move that renames them knows before it lists.
qulonglong CopyJobPrivate::sourcesNotReached() const
{
    return m_srcList.constEnd() - m_currentStatSrc;
}

// Bytes nobody is going to move are not work this job has to do, so they come off the total.
// Counting them as moved would say they went by in no time, inflating the speed and the time left.
void CopyJobPrivate::dropFromByteTotal(KIO::filesize_t size)
{
    Q_Q(CopyJob);
    if (size == KIO::invalidFilesize) {
        // A size nobody could work out was kept out of the total when the file was listed, so
        // there is nothing here to take off it. Subtracting it would empty the total instead.
        return;
    }
    m_totalSize = m_totalSize > size ? m_totalSize - size : 0;
    q->setTotalAmount(KJob::Bytes, m_totalSize);
}

void CopyJobPrivate::skip(const QUrl &sourceUrl, bool isDir)
{
    QUrl dir(sourceUrl);
    if (!isDir) {
        // Skipping a file: make sure not to delete the parent dir (#208418)
        dir = dir.adjusted(QUrl::RemoveFilename | QUrl::StripTrailingSlash);
    }
    while (dirsToRemove.removeAll(dir) > 0) {
        // Do not rely on rmdir() on the parent directories aborting.
        // Exclude the parent dirs explicitly.
        dir = dir.adjusted(QUrl::RemoveFilename | QUrl::StripTrailingSlash);
    }
}

bool CopyJobPrivate::shouldOverwriteDir(const QString &path) const
{
    if (m_bOverwriteAllDirs) {
        return true;
    }
    return m_overwriteList.contains(path);
}

bool CopyJobPrivate::shouldOverwriteFile(const QString &path) const
{
    if (m_bOverwriteAllFiles) {
        return true;
    }
    return m_overwriteList.contains(path);
}

bool CopyJobPrivate::shouldSkip(const QString &path) const
{
    for (const QString &skipPath : std::as_const(m_skipList)) {
        if (path.startsWith(skipPath)) {
            return true;
        }
    }
    return false;
}

void CopyJobPrivate::renameDirectory(const QList<CopyInfo>::iterator &it, const QUrl &newUrl)
{
    Q_Q(CopyJob);
    Q_EMIT q->renamed(q, (*it).uDest, newUrl); // for e.g. KPropertiesDialog

    const QString oldPath = Utils::slashAppended((*it).uDest.path());

    // Change the current one and strip the trailing '/'
    (*it).uDest = newUrl.adjusted(QUrl::StripTrailingSlash);

    const QString newPath = Utils::slashAppended(newUrl.path()); // With trailing slash

    QList<CopyInfo>::Iterator renamedirit = it;
    ++renamedirit;
    // Change the name of subdirectories inside the directory
    for (; renamedirit != dirsToCopy.end(); ++renamedirit) {
        QString path = (*renamedirit).uDest.path();
        if (path.startsWith(oldPath)) {
            QString n = path;
            n.replace(0, oldPath.length(), newPath);
            /*qDebug() << "dirs list:" << (*renamedirit).uSource.path()
                         << "was going to be" << path
                         << ", changed into" << n;*/
            (*renamedirit).uDest.setPath(n, QUrl::DecodedMode);
        }
    }
    // Change filenames inside the directory
    QList<CopyInfo>::Iterator renamefileit = filesToCopy.begin();
    for (; renamefileit != filesToCopy.end(); ++renamefileit) {
        QString path = (*renamefileit).uDest.path(QUrl::FullyDecoded);
        if (path.startsWith(oldPath)) {
            QString n = path;
            n.replace(0, oldPath.length(), newPath);
            /*qDebug() << "files list:" << (*renamefileit).uSource.path()
                         << "was going to be" << path
                         << ", changed into" << n;*/
            (*renamefileit).uDest.setPath(n, QUrl::DecodedMode);
        }
    }
}

void CopyJobPrivate::slotResultCreatingDirs(KJob *job)
{
    Q_Q(CopyJob);
    // The dir we are trying to create:
    QList<CopyInfo>::Iterator it = dirsToCopy.begin();
    // Was there an error creating a dir ?
    if (job->error()) {
        m_conflictError = job->error();
        if (m_conflictError == ERR_DIR_ALREADY_EXIST //
            || m_conflictError == ERR_FILE_ALREADY_EXIST) { // can't happen?
            QUrl oldURL = ((SimpleJob *)job)->url();
            // Should we skip automatically ?
            if (m_bAutoSkipDirs) {
                // We don't want to copy files in this directory, so we put it on the skip list
                const QString path = Utils::slashAppended(oldURL.path());
                m_skipList.append(path);
                skip(oldURL, true);
                dirsToCopy.erase(it); // Move on to next dir
            } else {
                // Did the user choose to overwrite already?
                const QString destDir = (*it).uDest.path();
                if (shouldOverwriteDir(destDir)) { // overwrite => just skip
                    Q_EMIT q->copyingDone(q, (*it).uSource, finalDestUrl((*it).uSource, (*it).uDest), (*it).mtime, true /* directory */, false /* renamed */);
                    dirsToCopy.erase(it); // Move on to next dir
                    ++m_processedDirs;
                } else {
                    if (m_bAutoRenameDirs) {
                        const QUrl destDirectory = (*it).uDest.adjusted(QUrl::RemoveFilename | QUrl::StripTrailingSlash);
                        const QString newName = KFileUtils::suggestName(destDirectory, (*it).uDest.fileName());
                        QUrl newUrl(destDirectory);
                        newUrl.setPath(Utils::concatPaths(newUrl.path(), newName));
                        renameDirectory(it, newUrl);
                    } else {
                        if (!KIO::delegateExtension<AskUserActionInterface *>(q)) {
                            q->Job::slotResult(job); // will set the error and emit result(this)
                            return;
                        }

                        Q_ASSERT(((SimpleJob *)job)->url() == (*it).uDest);
                        q->removeSubjob(job);
                        Q_ASSERT(!q->hasSubjobs()); // We should have only one job at a time ...

                        // We need to stat the existing dir, to get its last-modification time
                        QUrl existingDest((*it).uDest);
                        SimpleJob *newJob = KIO::stat(existingDest, StatJob::DestinationSide, KIO::StatDefaultDetails, KIO::HideProgressInfo);
                        qCDebug(KIO_COPYJOB_DEBUG) << "KIO::stat for resolving conflict on" << existingDest;
                        state = STATE_CONFLICT_CREATING_DIRS;
                        q->addSubjob(newJob);
                        return; // Don't move to next dir yet !
                    }
                }
            }
        } else {
            // Severe error, abort
            q->Job::slotResult(job); // will set the error and emit result(this)
            return;
        }
    } else { // no error : remove from list, to move on to next dir
        // this is required for the undo feature
        Q_EMIT q->copyingDone(q, (*it).uSource, finalDestUrl((*it).uSource, (*it).uDest), (*it).mtime, true, false);
        m_directoriesCopied.push_back(*it);
        dirsToCopy.erase(it);
        ++m_processedDirs;
    }

    q->removeSubjob(job);
    Q_ASSERT(!q->hasSubjobs()); // We should have only one job at a time ...
    createNextDir();
}

void CopyJobPrivate::slotResultConflictCreatingDirs(KJob *job)
{
    Q_Q(CopyJob);
    // We come here after a conflict has been detected and we've stated the existing dir

    // The dir we were trying to create:
    QList<CopyInfo>::Iterator it = dirsToCopy.begin();

    const UDSEntry entry = ((KIO::StatJob *)job)->statResult();

    QDateTime destmtime;
    QDateTime destctime;
    const KIO::filesize_t destsize = entry.numberValue(KIO::UDSEntry::UDS_SIZE);
    const QString linkDest = entry.stringValue(KIO::UDSEntry::UDS_LINK_DEST);

    q->removeSubjob(job);
    Q_ASSERT(!q->hasSubjobs()); // We should have only one job at a time ...

    // Always multi and skip (since there are files after that)
    RenameDialog_Options options(RenameDialog_MultipleItems | RenameDialog_Skip | RenameDialog_DestIsDirectory);
    // Overwrite only if the existing thing is a dir (no chance with a file)
    if (m_conflictError == ERR_DIR_ALREADY_EXIST) {
        // We are in slotResultConflictCreatingDirs(), so the source is a dir
        options |= RenameDialog_SourceIsDirectory;

        if ((*it).uSource == (*it).uDest
            || ((*it).uSource.scheme() == (*it).uDest.scheme() && (*it).uSource.adjusted(QUrl::StripTrailingSlash).path() == linkDest)) {
            options |= RenameDialog_OverwriteItself;
        } else {
            options |= RenameDialog_Overwrite;
            destmtime = QDateTime::fromSecsSinceEpoch(entry.numberValue(KIO::UDSEntry::UDS_MODIFICATION_TIME, -1), QTimeZone::UTC);
            const long long mTimeNsOffset = entry.numberValue(KIO::UDSEntry::UDS_MODIFICATION_TIME_NS_OFFSET, -1);
            if (mTimeNsOffset != -1) {
                destmtime = destmtime.addMSecs(mTimeNsOffset / 1000000);
            }
            destctime = QDateTime::fromSecsSinceEpoch(entry.numberValue(KIO::UDSEntry::UDS_CREATION_TIME, -1), QTimeZone::UTC);
            const long long cTimeNsOffset = entry.numberValue(KIO::UDSEntry::UDS_CREATION_TIME_NS_OFFSET, -1);
            if (cTimeNsOffset != -1) {
                destctime = destctime.addMSecs(cTimeNsOffset / 1000000);
            }
        }
    }

    if (m_reportTimer) {
        m_reportTimer->stop();
    }

    auto *askUserActionInterface = KIO::delegateExtension<KIO::AskUserActionInterface *>(q);

    auto renameSignal = &KIO::AskUserActionInterface::askUserRenameResult;
    QObject::connect(askUserActionInterface, renameSignal, q, [=, this](RenameDialog_Result result, const QUrl &newUrl, KJob *parentJob) {
        Q_ASSERT(parentJob == q);
        // Only receive askUserRenameResult once per rename dialog
        QObject::disconnect(askUserActionInterface, renameSignal, q, nullptr);

        if (m_reportTimer) {
            m_reportTimer->start(s_reportTimeout);
        }

        const QString existingDest = (*it).uDest.path();

        switch (result) {
        case Result_Cancel:
            q->setError(ERR_USER_CANCELED);
            q->emitResult();
            return;
        case Result_AutoRename:
            m_bAutoRenameDirs = true;
            // fall through
            Q_FALLTHROUGH();
        case Result_Rename:
            renameDirectory(it, newUrl);
            break;
        case Result_AutoSkip:
            m_bAutoSkipDirs = true;
            // fall through
            Q_FALLTHROUGH();
        case Result_Skip:
            m_skipList.append(Utils::slashAppended(existingDest));
            skip((*it).uSource, true);
            // Move on to next dir. Not one this job processed, as with a file it did not move.
            dirsToCopy.erase(it);
            break;
        case Result_Overwrite:
            m_overwriteList.insert(existingDest);
            Q_EMIT q->copyingDone(q, (*it).uSource, finalDestUrl((*it).uSource, (*it).uDest), (*it).mtime, true /* directory */, false /* renamed */);
            // Move on to next dir
            dirsToCopy.erase(it);
            ++m_processedDirs;
            break;
        case Result_OverwriteAll:
            m_bOverwriteAllDirs = true;
            Q_EMIT q->copyingDone(q, (*it).uSource, finalDestUrl((*it).uSource, (*it).uDest), (*it).mtime, true /* directory */, false /* renamed */);
            // Move on to next dir
            dirsToCopy.erase(it);
            ++m_processedDirs;
            break;
        default:
            Q_ASSERT(0);
        }
        state = STATE_CREATING_DIRS;
        createNextDir();
    });

    /* clang-format off */
    askUserActionInterface->askUserRename(q, i18n("Folder Already Exists"),
                                          (*it).uSource, (*it).uDest,
                                          options,
                                          (*it).size, destsize,
                                          (*it).ctime, destctime,
                                          (*it).mtime, destmtime);
    /* clang-format on */
}

void CopyJobPrivate::createNextDir()
{
    Q_Q(CopyJob);

    // Take first dir to create out of list
    QList<CopyInfo>::Iterator it = dirsToCopy.begin();
    // Is this URL on the skip list or the overwrite list ?
    while (it != dirsToCopy.end()) {
        const QString dir = it->uDest.path();
        if (shouldSkip(dir)) {
            it = dirsToCopy.erase(it);
        } else {
            break;
        }
    }

    if (it != dirsToCopy.end()) { // any dir to create, finally ?
        KFileSystemType::Type destFileSystem = KFileSystemType::Unknown;
        if (it->uDest.isLocalFile()) {
            // uDest doesn't exist yet, check the filesystem of the parent dir
            destFileSystem = destinationFileSystemType(it->uDest.adjusted(QUrl::StripTrailingSlash | QUrl::RemoveFilename).toLocalFile());
        }
        if (KIOPrivate::destinationDisallowsMsdosChars(it->uDest, destFileSystem)) {
            const QString dirName = it->uDest.adjusted(QUrl::StripTrailingSlash).fileName();
            if (KIOPrivate::hasMsdosInvalidChars(dirName)) {
                // We already asked the user?
                if (m_autoReplaceInvalidChars) {
                    processCreateNextDir(it, KIO::Result_ReplaceInvalidChars);
                    return;
                } else if (m_autoSkipDirsWithInvalidChars) {
                    processCreateNextDir(it, KIO::Result_Skip);
                    return;
                }

                const QString msg = invalidCharsSupportMsg(it->uDest.toDisplayString(QUrl::PreferLocalFile),
                                                           KIOPrivate::destinationFileSystemName(it->uDest, destFileSystem),
                                                           true /* isDir */);

                if (auto *askUserActionInterface = KIO::delegateExtension<KIO::AskUserActionInterface *>(q)) {
                    SkipDialog_Options options = KIO::SkipDialog_Replace_Invalid_Chars;
                    if (dirsToCopy.size() > 1) {
                        options |= SkipDialog_MultipleItems;
                    }

                    auto skipSignal = &KIO::AskUserActionInterface::askUserSkipResult;
                    QObject::connect(askUserActionInterface, skipSignal, q, [=, this](SkipDialog_Result result, KJob *parentJob) {
                        Q_ASSERT(parentJob == q);

                        // Only receive askUserSkipResult once per skip dialog
                        QObject::disconnect(askUserActionInterface, skipSignal, q, nullptr);

                        processCreateNextDir(it, result);
                    });

                    askUserActionInterface->askUserSkip(q, options, msg);

                    return;
                } else { // No Job Ui delegate
                    qCWarning(KIO_COPYJOB_DEBUG) << msg;
                    q->emitResult();
                    return;
                }
            }
        }

        processCreateNextDir(it, -1);
    } else { // we have finished creating dirs
        q->setProcessedAmount(KJob::Directories, m_processedDirs); // make sure final number appears

        if (m_mode == CopyJob::Move) {
            // Now we know which dirs hold the files we're going to delete.
            // To speed things up and prevent double-notification, we disable KDirWatch
            // on those dirs temporarily (using KDirWatch::self, that's the instance
            // used by e.g. kdirlister).
            for (const auto &dir : m_parentDirs) {
                KDirWatch::self()->stopDirScan(dir);
            }
        }

        state = STATE_COPYING_FILES;
        copyNextFile();
    }
}

void CopyJobPrivate::processCreateNextDir(const QList<CopyInfo>::Iterator &it, int result)
{
    Q_Q(CopyJob);

    switch (result) {
    case Result_Cancel:
        q->setError(ERR_USER_CANCELED);
        q->emitResult();
        return;
    case KIO::Result_ReplaceAllInvalidChars:
        m_autoReplaceInvalidChars = true;
        Q_FALLTHROUGH();
    case KIO::Result_ReplaceInvalidChars: {
        QUrl newUrl = it->uDest.adjusted(QUrl::StripTrailingSlash);
        cleanMsdosDestFileName(newUrl);
        renameDirectory(it, newUrl);
        break;
    }
    case KIO::Result_AutoSkip:
        m_autoSkipDirsWithInvalidChars = true;
        Q_FALLTHROUGH();
    case KIO::Result_Skip:
        m_skipList.append(Utils::slashAppended(it->uDest.path()));
        skip(it->uSource, true);
        dirsToCopy.erase(it); // Move on to next dir
        createNextDir();
        return;
    default:
        break;
    }

    // Create the directory - with default permissions so that we can put files into it
    // TODO : change permissions once all is finished; but for stuff coming from CDROM it sucks...
    KIO::MkdirJob *newjob = KIO::mkdir(it->uDest, -1);
    newjob->setOwnership(it->uid, it->gid);
    newjob->setParentJob(q);
    if (shouldOverwriteFile(it->uDest.path())) { // if we are overwriting an existing file or symlink
        newjob->addMetaData(QStringLiteral("overwrite"), QStringLiteral("true"));
    }
    // A copied file keeps its extended attributes, and a copied folder keeps its user ones, such as view
    // properties and tags. The worker of the destination reads the source, so both have to be local.
    if (it->uSource.isLocalFile() && it->uDest.isLocalFile()) {
        newjob->addMetaData(QStringLiteral("copy-xattrs-from"), it->uSource.toLocalFile());
    }

    m_currentDestURL = it->uDest;
    m_bURLDirty = true;

    q->addSubjob(newjob);
}

void CopyJobPrivate::slotResultCopyingFiles(KJob *job)
{
    Q_Q(CopyJob);
    m_fileInFlight = false; // the copy is over, whatever it came back with
    // The file we were trying to copy:
    QList<CopyInfo>::Iterator it = filesToCopy.begin();
    if (job->error()) {
        // Should we skip automatically ?
        if (m_bAutoSkipFiles) {
            skip((*it).uSource, false);
            ++m_skippedFiles;
            dropFromByteTotal((*it).size);
            m_fileProcessedSize = 0;
            filesToCopy.erase(it); // Move on to next file
        } else {
            m_conflictError = job->error(); // save for later
            // Existing dest ?
            if (m_conflictError == ERR_FILE_ALREADY_EXIST //
                || m_conflictError == ERR_DIR_ALREADY_EXIST //
                || m_conflictError == ERR_IDENTICAL_FILES) {
                if (m_bAutoRenameFiles) {
                    QUrl destDirectory = (*it).uDest.adjusted(QUrl::RemoveFilename | QUrl::StripTrailingSlash);
                    const QString newName = KFileUtils::suggestName(destDirectory, (*it).uDest.fileName());
                    QUrl newDest(destDirectory);
                    newDest.setPath(Utils::concatPaths(newDest.path(), newName));
                    Q_EMIT q->renamed(q, (*it).uDest, newDest); // for e.g. kpropsdlg
                    (*it).uDest = newDest;
                } else {
                    if (!KIO::delegateExtension<AskUserActionInterface *>(q)) {
                        finishWithError(job);
                        return;
                    }

                    q->removeSubjob(job);
                    Q_ASSERT(!q->hasSubjobs());
                    // We need to stat the existing file, to get its last-modification time
                    QUrl existingFile((*it).uDest);
                    SimpleJob *newJob =
                        KIO::stat(existingFile, StatJob::DestinationSide, KIO::StatDetail::StatBasic | KIO::StatDetail::StatTime, KIO::HideProgressInfo);
                    qCDebug(KIO_COPYJOB_DEBUG) << "KIO::stat for resolving conflict on" << existingFile;
                    state = STATE_CONFLICT_COPYING_FILES;
                    q->addSubjob(newJob);
                    return; // Don't move to next file yet !
                }
            } else {
                if (m_bCurrentOperationIsLink && qobject_cast<KIO::DeleteJob *>(job)) {
                    // Very special case, see a few lines below
                    // We are deleting the source of a symlink we successfully moved... ignore error
                    m_fileProcessedSize = (*it).size;
                    ++m_processedFiles;
                    filesToCopy.erase(it);
                } else {
                    if (!KIO::delegateExtension<AskUserActionInterface *>(q)) {
                        finishWithError(job);
                        return;
                    }

                    // Go directly to the conflict resolution, there is nothing to stat
                    slotResultErrorCopyingFiles(job);
                    return;
                }
            }
        }
    } else { // no error
        // Special case for moving links. That operation needs two jobs, unlike others.
        if (m_bCurrentOperationIsLink //
            && m_mode == CopyJob::Move //
            && !qobject_cast<KIO::DeleteJob *>(job) // Deleting source not already done
        ) {
            q->removeSubjob(job);
            Q_ASSERT(!q->hasSubjobs());
            // The only problem with this trick is that the error handling for this del operation
            // is not going to be right... see 'Very special case' above.
            KIO::Job *newjob = KIO::del((*it).uSource, HideProgressInfo);
            newjob->setParentJob(q);
            q->addSubjob(newjob);
            return; // Don't move to next file yet !
        }

        const QUrl finalUrl = finalDestUrl((*it).uSource, (*it).uDest);

        if (m_bCurrentOperationIsLink) {
            QString target = (m_mode == CopyJob::Link ? (*it).uSource.path() : (*it).linkDest);
            // required for the undo feature
            Q_EMIT q->copyingLinkDone(q, (*it).uSource, target, finalUrl);
        } else {
            if (auto *fileJob = qobject_cast<KIO::FileCopyJob *>(job); fileJob && KIO::sourceKeptUntilFlushed(fileJob)) {
                // Reported once its source is deleted
                m_keptSources.append({*it, finalUrl});
            } else {
                reportFileDone(*it, finalUrl);
            }
            if (m_freeSpace != KIO::invalidFilesize && (*it).size != KIO::invalidFilesize) {
                m_freeSpace -= (*it).size;
            }
        }
        // remove from list, to move on to next file
        filesToCopy.erase(it);
        ++m_processedFiles;
    }

    // clear processed size for last file and add it to overall processed size
    m_processedSize += m_fileProcessedSize;
    m_fileProcessedSize = 0;

    qCDebug(KIO_COPYJOB_DEBUG) << filesToCopy.count() << "files remaining";

    // Merge metadata from subjob
    KIO::Job *kiojob = qobject_cast<KIO::Job *>(job);
    Q_ASSERT(kiojob);
    m_incomingMetaData += kiojob->metaData();
    q->removeSubjob(job);
    Q_ASSERT(!q->hasSubjobs()); // We should have only one job at a time ...
    copyNextFile();
}

void CopyJobPrivate::slotResultErrorCopyingFiles(KJob *job)
{
    Q_Q(CopyJob);
    // We come here after a conflict has been detected and we've stated the existing file
    // The file we were trying to create:
    QList<CopyInfo>::Iterator it = filesToCopy.begin();

    RenameDialog_Result res = Result_Cancel;

    if (m_reportTimer) {
        m_reportTimer->stop();
    }

    q->removeSubjob(job);
    Q_ASSERT(!q->hasSubjobs());
    auto *askUserActionInterface = KIO::delegateExtension<KIO::AskUserActionInterface *>(q);

    if (m_conflictError == ERR_FILE_ALREADY_EXIST //
        || m_conflictError == ERR_DIR_ALREADY_EXIST //
        || m_conflictError == ERR_IDENTICAL_FILES) {
        // Its modification time:
        const UDSEntry entry = static_cast<KIO::StatJob *>(job)->statResult();

        QDateTime destmtime;
        QDateTime destctime;
        const KIO::filesize_t destsize = entry.numberValue(KIO::UDSEntry::UDS_SIZE);
        const QString linkDest = entry.stringValue(KIO::UDSEntry::UDS_LINK_DEST);

        // Offer overwrite only if the existing thing is a file
        // If src==dest, use "overwrite-itself"
        RenameDialog_Options options;
        bool isDir = true;

        if (m_conflictError == ERR_DIR_ALREADY_EXIST) {
            options = RenameDialog_DestIsDirectory;
        } else {
            if ((*it).uSource == (*it).uDest
                || ((*it).uSource.scheme() == (*it).uDest.scheme() && (*it).uSource.adjusted(QUrl::StripTrailingSlash).path() == linkDest)) {
                options = RenameDialog_OverwriteItself;
            } else {
                const long long mTime = entry.numberValue(KIO::UDSEntry::UDS_MODIFICATION_TIME, -1);

                QDateTime destMTimeStamp;
                if (mTime != -1) {
                    destMTimeStamp = QDateTime::fromSecsSinceEpoch(mTime, QTimeZone::UTC);
                }
                const long long mTimeNsOffset = entry.numberValue(KIO::UDSEntry::UDS_MODIFICATION_TIME_NS_OFFSET, -1);
                if (mTimeNsOffset != -1) {
                    destMTimeStamp = destMTimeStamp.addMSecs(mTimeNsOffset / 1000000);
                }
                if (m_bOverwriteWhenOlder && (*it).mtime.isValid() && destMTimeStamp.isValid()) {
                    if ((*it).mtime > destMTimeStamp) {
                        qCDebug(KIO_COPYJOB_DEBUG) << "dest is older, overwriting" << (*it).uDest;
                        res = Result_Overwrite;
                    } else {
                        qCDebug(KIO_COPYJOB_DEBUG) << "dest is newer, skipping" << (*it).uDest;
                        res = Result_Skip;
                    }
                } else {
                    // These timestamps are used only when RenameDialog_Overwrite is set.
                    destmtime = destMTimeStamp;
                    destctime = QDateTime::fromSecsSinceEpoch(entry.numberValue(KIO::UDSEntry::UDS_CREATION_TIME, -1), QTimeZone::UTC);

                    options = RenameDialog_Overwrite;
                }
            }
            isDir = false;
        }

        // if no preset value was set
        if (res == Result_Cancel) {
            if (!m_bSingleFileCopy) {
                options = RenameDialog_Options(options | RenameDialog_MultipleItems | RenameDialog_Skip);
            }

            const QString title = !isDir ? i18n("File Already Exists") : i18n("Already Exists as Folder");

            auto renameSignal = &KIO::AskUserActionInterface::askUserRenameResult;
            QObject::connect(askUserActionInterface, renameSignal, q, [=, this](RenameDialog_Result result, const QUrl &newUrl, KJob *parentJob) {
                Q_ASSERT(parentJob == q);
                // Only receive askUserRenameResult once per rename dialog
                QObject::disconnect(askUserActionInterface, renameSignal, q, nullptr);
                processFileRenameDialogResult(it, result, newUrl, destmtime);
            });

            /* clang-format off */
            askUserActionInterface->askUserRename(q, title,
                                                  (*it).uSource, (*it).uDest,
                                                  options,
                                                  (*it).size, destsize,
                                                  (*it).ctime, destctime,
                                                  (*it).mtime, destmtime); /* clang-format on */
            return;
        }
    } else {
        if (job->error() == ERR_USER_CANCELED) {
            res = Result_Cancel;
        } else if (!askUserActionInterface) {
            finishWithError(job);
            return;
        } else {
            SkipDialog_Options options;
            if (filesToCopy.count() > 1) {
                options |= SkipDialog_MultipleItems;
            }

            auto skipSignal = &KIO::AskUserActionInterface::askUserSkipResult;
            QObject::connect(askUserActionInterface, skipSignal, q, [=, this](SkipDialog_Result result, KJob *parentJob) {
                Q_ASSERT(parentJob == q);
                // Only receive askUserSkipResult once per skip dialog
                QObject::disconnect(askUserActionInterface, skipSignal, q, nullptr);
                processFileRenameDialogResult(it, result, QUrl() /* no new url in skip */, QDateTime{});
            });

            askUserActionInterface->askUserSkip(q, options, job->errorString());
            return;
        }
    }

    processFileRenameDialogResult(it, res, QUrl{}, QDateTime{});
}

void CopyJobPrivate::processFileRenameDialogResult(const QList<CopyInfo>::Iterator &it,
                                                   RenameDialog_Result result,
                                                   const QUrl &newUrl,
                                                   const QDateTime &destmtime)
{
    Q_Q(CopyJob);

    if (m_reportTimer) {
        m_reportTimer->start(s_reportTimeout);
    }

    if (result == Result_OverwriteWhenOlder) {
        m_bOverwriteWhenOlder = true;
        if ((*it).mtime > destmtime) {
            qCDebug(KIO_COPYJOB_DEBUG) << "dest is older, overwriting" << (*it).uDest;
            result = Result_Overwrite;
        } else {
            qCDebug(KIO_COPYJOB_DEBUG) << "dest is newer, skipping" << (*it).uDest;
            result = Result_Skip;
        }
    }

    switch (result) {
    case Result_Cancel:
        q->setError(ERR_USER_CANCELED);
        q->emitResult();
        return;
    case Result_AutoRename:
        m_bAutoRenameFiles = true;
        // fall through
        Q_FALLTHROUGH();
    case Result_Rename: {
        Q_EMIT q->renamed(q, (*it).uDest, newUrl); // for e.g. kpropsdlg
        (*it).uDest = newUrl;
        m_bURLDirty = true;
        break;
    }
    case Result_AutoSkip:
        m_bAutoSkipFiles = true;
        // fall through
        Q_FALLTHROUGH();
    case Result_Skip:
        // Move on to next file
        skip((*it).uSource, false);
        ++m_skippedFiles;
        dropFromByteTotal((*it).size);
        // A file can be skipped part way through, when the copy of it failed rather than when it
        // was found to be in the way. What was moved of it goes with the rest of it.
        m_fileProcessedSize = 0;
        filesToCopy.erase(it);
        break;
    case Result_OverwriteAll:
        m_bOverwriteAllFiles = true;
        break;
    case Result_Overwrite:
        // Add to overwrite list, so that copyNextFile knows to overwrite
        m_overwriteList.insert((*it).uDest.path());
        break;
    case Result_Retry:
        // Do nothing, copy file again
        break;
    default:
        Q_ASSERT(0);
    }
    state = STATE_COPYING_FILES;
    copyNextFile();
}

KIO::Job *CopyJobPrivate::linkNextFile(const QUrl &uSource, const QUrl &uDest, JobFlags flags)
{
    qCDebug(KIO_COPYJOB_DEBUG) << "Linking";
    if (compareUrls(uSource, uDest)) {
        // This is the case of creating a real symlink
        KIO::SimpleJob *newJob = KIO::symlink(uSource.path(), uDest, flags | HideProgressInfo /*no GUI*/);
        newJob->setParentJob(q_func());
        qCDebug(KIO_COPYJOB_DEBUG) << "Linking target=" << uSource.path() << "link=" << uDest;
        // emit linking( this, uSource.path(), uDest );
        m_bCurrentOperationIsLink = true;
        m_currentSrcURL = uSource;
        m_currentDestURL = uDest;
        m_bURLDirty = true;
        // Observer::self()->slotCopying( this, uSource, uDest ); // should be slotLinking perhaps
        return newJob;
    } else {
        Q_Q(CopyJob);
        qCDebug(KIO_COPYJOB_DEBUG) << "Linking URL=" << uSource << "link=" << uDest;
        if (uDest.isLocalFile()) {
            // if the source is a devices url, handle it a littlebit special

            QString path = uDest.toLocalFile();
            qCDebug(KIO_COPYJOB_DEBUG) << "path=" << path;
            QFile f(path);
            if (f.open(QIODevice::ReadWrite)) {
                f.close();
                KDesktopFile desktopFile(path);
                KConfigGroup config = desktopFile.desktopGroup();
                QUrl url = uSource;
                url.setPassword(QString());
                config.writePathEntry("URL", url.toString());
                config.writeEntry("Name", url.toString());
                config.writeEntry("Type", QStringLiteral("Link"));
                QString protocol = uSource.scheme();
                if (protocol == QLatin1String("ftp")) {
                    config.writeEntry("Icon", QStringLiteral("folder-remote"));
                } else if (protocol == QLatin1String("http") || protocol == QLatin1String("https")) {
                    config.writeEntry("Icon", QStringLiteral("text-html"));
                } else if (protocol == QLatin1String("info")) {
                    config.writeEntry("Icon", QStringLiteral("text-x-texinfo"));
                } else if (protocol == QLatin1String("mailto")) { // sven:
                    config.writeEntry("Icon", QStringLiteral("internet-mail")); // added mailto: support
                } else if (protocol == QLatin1String("trash") && url.path().length() <= 1) { // trash:/ link
                    config.writeEntry("Name", i18n("Trash"));
                    config.writeEntry("Icon", QStringLiteral("user-trash-full"));
                    config.writeEntry("EmptyIcon", QStringLiteral("user-trash"));
                } else {
                    config.writeEntry("Icon", QStringLiteral("unknown"));
                }
                config.sync();
                filesToCopy.erase(filesToCopy.begin()); // done with this one, move on
                ++m_processedFiles;
                copyNextFile();
                return nullptr;
            } else {
                qCDebug(KIO_COPYJOB_DEBUG) << "ERR_CANNOT_OPEN_FOR_WRITING";
                q->setError(ERR_CANNOT_OPEN_FOR_WRITING);
                q->setErrorText(uDest.toLocalFile());
                q->emitResult();
                return nullptr;
            }
        } else {
            // Todo: not show "link" on remote dirs if the src urls are not from the same protocol+host+...
            q->setError(ERR_CANNOT_SYMLINK);
            q->setErrorText(uDest.toDisplayString());
            q->emitResult();
            return nullptr;
        }
    }
}

bool CopyJobPrivate::handleMsdosFsQuirks(QList<CopyInfo>::Iterator it, KFileSystemType::Type fsType)
{
    Q_Q(CopyJob);

    QString msg;
    SkipDialog_Options options;
    SkipType skipType = NoSkipType;

    if (isFatFs(fsType) && !it->linkDest.isEmpty()) { // Copying a symlink
        skipType = SkipFatSymlinks;
        if (m_autoSkipFatSymlinks) { // Have we already asked the user?
            processCopyNextFile(it, KIO::Result_Skip, skipType);
            return true;
        }
        options = KIO::SkipDialog_Hide_Retry;
        msg = symlinkSupportMsg(it->uDest.toLocalFile(), KFileSystemType::fileSystemName(fsType));
    } else if (KIOPrivate::hasMsdosInvalidChars(it->uDest.fileName())) {
        skipType = SkipInvalidChars;
        if (m_autoReplaceInvalidChars) { // Have we already asked the user?
            processCopyNextFile(it, KIO::Result_ReplaceInvalidChars, skipType);
            return true;
        } else if (m_autoSkipFilesWithInvalidChars) { // Have we already asked the user?
            processCopyNextFile(it, KIO::Result_Skip, skipType);
            return true;
        }

        options = KIO::SkipDialog_Replace_Invalid_Chars;
        msg = invalidCharsSupportMsg(it->uDest.toDisplayString(QUrl::PreferLocalFile), KIOPrivate::destinationFileSystemName(it->uDest, fsType));
    }

    if (!msg.isEmpty()) {
        if (auto *askUserActionInterface = KIO::delegateExtension<KIO::AskUserActionInterface *>(q)) {
            if (filesToCopy.size() > 1) {
                options |= SkipDialog_MultipleItems;
            }

            auto skipSignal = &KIO::AskUserActionInterface::askUserSkipResult;
            QObject::connect(askUserActionInterface, skipSignal, q, [=, this](SkipDialog_Result result, KJob *parentJob) {
                Q_ASSERT(parentJob == q);
                // Only receive askUserSkipResult once per skip dialog
                QObject::disconnect(askUserActionInterface, skipSignal, q, nullptr);

                processCopyNextFile(it, result, skipType);
            });

            askUserActionInterface->askUserSkip(q, options, msg);

            return true;
        } else { // No Job Ui delegate
            qCWarning(KIO_COPYJOB_DEBUG) << msg;
            q->emitResult();
            return true;
        }
    }

    return false; // Not handled, move on
}

// After "Replace All" or "Skip All" for a disallowed name, the other such names are replaced or
// dropped at once, so that each of them does not end a batch.
void CopyJobPrivate::applyInvalidCharsAnswer()
{
    if (m_invalidCharsAnswerApplied || !(m_autoReplaceInvalidChars || m_autoSkipFilesWithInvalidChars)) {
        return;
    }
    const KFileSystemType::Type fsType = globalDestFsType();
    if (!KIOPrivate::destinationDisallowsMsdosChars(m_globalDest, fsType)) {
        return;
    }
    m_invalidCharsAnswerApplied = true;

    // handleMsdosFsQuirks() asks about a symlink to FAT as a symlink.
    const auto hasInvalidName = [fatFs = isFatFs(fsType)](const CopyInfo &ci) {
        return (!fatFs || ci.linkDest.isEmpty()) && KIOPrivate::hasMsdosInvalidChars(ci.uDest.fileName());
    };
    if (m_autoReplaceInvalidChars) {
        for (CopyInfo &ci : filesToCopy) {
            if (hasInvalidName(ci)) {
                cleanMsdosDestFileName(ci.uDest);
            }
        }
        return;
    }
    KIO::filesize_t skippedBytes = 0;
    const qsizetype removed = filesToCopy.removeIf([&](const CopyInfo &ci) {
        if (!hasInvalidName(ci)) {
            return false;
        }
        if (ci.size != KIO::invalidFilesize) {
            skippedBytes += ci.size;
        }
        return true;
    });
    m_skippedFiles += int(removed);
    if (skippedBytes > 0) {
        dropFromByteTotal(skippedBytes);
    }
}

// A mount on local storage, judged on the folder the destination resolves to. The worker defers
// the files of a network or FUSE mount below it, and a file that it cannot create or write, such as
// a name that FAT refuses.
bool CopyJobPrivate::batchDestinationEligible()
{
    if (m_batchDestEligibility == BatchDestEligibility::Unknown) {
        m_batchDestEligibility = BatchDestEligibility::NotEligible;
        if (m_globalDest.isLocalFile()) {
            const QString destPath = m_globalDest.toLocalFile();
            const QString resolvedDest = QFileInfo(destPath).canonicalFilePath();
            const KMountPoint::Ptr destMp = KMountPoint::currentMountPointForPath(resolvedDest.isEmpty() ? destPath : resolvedDest);
            if (destMp && !destMp->isOnRemoteStorage()) {
                m_batchDestEligibility = BatchDestEligibility::Eligible;
                m_batchDestFlags = destMp->testFileSystemFlag(KMountPoint::SupportsFileCloning) ? KIO::BatchCopyFlagReflink : 0;
                m_batchDestDisallowsMsdosChars = KIOPrivate::destinationDisallowsMsdosChars(m_globalDest, globalDestFsType());
                m_batchDestIsFat32 = globalDestFsType() == KFileSystemType::Fat;
            }
        }
    }
    return m_batchDestEligibility == BatchDestEligibility::Eligible;
}

CopyJobPrivate::BatchRun CopyJobPrivate::nextBatchRun() const
{
    // Symlinks, special files, files a batch deferred and files to skip are copied one by one. So are
    // a name with a character that FAT and NTFS disallow, which the user is asked about, and a file
    // too large for FAT32, which fails the job.
    const auto batchable = [this](const CopyInfo &ci) {
        const bool nameDisallowed = m_batchDestDisallowsMsdosChars && KIOPrivate::hasMsdosInvalidChars(ci.uDest.fileName());
        const bool tooLargeForDest = m_batchDestIsFat32 && isTooLargeForFat32(ci.size);
        return ci.linkDest.isEmpty() && ci.isRegularFile && ci.uSource.isLocalFile() && ci.uDest.isLocalFile() && !ci.deferred && !shouldSkip(ci.uDest.path())
            && !nameDisallowed && !tooLargeForDest;
    };
    BatchRun run;
    for (const CopyInfo &ci : std::as_const(filesToCopy) | std::views::take(KIO::BatchCopyMaxFiles) | std::views::take_while(batchable)) {
        ++run.fileCount;
        if (ci.size != KIO::invalidFilesize) {
            run.bytes += ci.size;
        }
    }
    return run;
}

bool CopyJobPrivate::tryBatchCopyFiles()
{
    Q_Q(CopyJob);

    if (m_mode != CopyJob::Copy || !m_useBatchCopy) {
        return false;
    }
    // These modes decide file by file.
    if (m_bOverwriteWhenOlder || m_bAutoSkipFiles || m_bAutoRenameFiles) {
        return false;
    }
    // Unless every file may be overwritten, the worker defers an existing destination. It gives
    // each new file the permissions of its source.
    if (m_defaultPermissions || m_ignoreSourcePermissions) {
        return false;
    }
    if (!batchDestinationEligible()) {
        return false;
    }

    const BatchRun run = nextBatchRun();
    if (run.fileCount < 2) {
        return false;
    }
    // Copied one by one, the run reports which file does not fit.
    if (!mayFit(run.bytes)) {
        return false;
    }

    // Only for a run that goes: when it does not, this function runs again for each file.
    KIO::BatchCopyRequest request;
    request.flags = m_batchDestFlags;
    if (m_bOverwriteAllFiles) {
        request.flags |= KIO::BatchCopyFlagOverwrite;
    }
    request.files.reserve(run.fileCount);
    for (const CopyInfo &ci : std::as_const(filesToCopy) | std::views::take(run.fileCount)) {
        request.files.append({ci.uSource.toLocalFile(), ci.uDest.toLocalFile()});
    }

    // The answer and the progress of the batch come back on the data channel.
    KIO::SpecialJob *job = new KIO::SpecialJob(m_globalDest, KIO::writeBatchCopyRequest(request));
    job->setParentJob(q);
    m_batchCount = run.fileCount;
    m_batchDeferred.clear();
    m_batchAnswered = false;
    m_batchReported.clear();
    m_batchInFlight = -1;
    state = STATE_COPYING_FILES_BATCH;
#ifdef BUILD_TESTING
    ++s_batchCopyCommandsSent;
#endif

    q->addSubjob(job);
    q->connect(job, &Job::processedSize, q, [this](KJob *j, qulonglong processedSize) {
        slotProcessedSize(j, processedSize);
    });
    q->connect(job, &KIO::TransferJob::data, q, [this](KJob *, const QByteArray &data) {
        slotBatchCopyData(data);
    });
    return true;
}

// See BatchCopyPacketKind. A packet that does not decode is dropped, the result of the batch
// still accounts for every file.
void CopyJobPrivate::slotBatchCopyData(const QByteArray &data)
{
    const KIO::BatchCopyPacket packet = KIO::readBatchCopyPacket(data);
    if (const auto *answer = std::get_if<KIO::BatchCopyAnswer>(&packet)) {
        batchAnswerReceived(answer->deferred);
    } else if (const auto *progress = std::get_if<KIO::BatchCopyProgress>(&packet)) {
        batchProgressReceived(progress->current, progress->finished);
    }
}

void CopyJobPrivate::batchAnswerReceived(const QList<qint32> &deferred)
{
    for (const qint32 idx : std::as_const(deferred)) {
        if (idx >= 0 && idx < m_batchCount) {
            m_batchDeferred.insert(idx);
        }
    }
    m_batchAnswered = true;
}

void CopyJobPrivate::batchProgressReceived(qint32 current, const QList<qint32> &done)
{
    Q_Q(CopyJob);
    bool reported = false;
    for (const qint32 idx : std::as_const(done)) {
        if (idx >= 0 && idx < m_batchCount && !m_batchReported.contains(idx)) {
            m_batchReported.insert(idx);
            reported = true;
            const CopyInfo &ci = filesToCopy.at(idx);
            Q_EMIT q->copyingDone(q, ci.uSource, finalDestUrl(ci.uSource, ci.uDest), ci.mtime, false /*directory*/, false /*renamed*/);
        }
    }
    const int inFlight = (current >= 0 && current < m_batchCount) ? current : -1;
    const bool currentChanged = inFlight >= 0 && inFlight != m_batchInFlight;
    m_batchInFlight = inFlight;
    if (currentChanged) {
        const CopyInfo &ci = filesToCopy.at(m_batchInFlight);
        m_currentSrcURL = ci.uSource;
        m_currentDestURL = ci.uDest;
        m_bURLDirty = true;
    }
    if (currentChanged || reported) {
        slotReport();
    }
}

void CopyJobPrivate::slotResultCopyingBatch(KJob *job)
{
    Q_Q(CopyJob);
    const int fileCount = m_batchCount;
    m_batchCount = 0;
    m_batchInFlight = -1;
    KIO::Job *kiojob = qobject_cast<KIO::Job *>(job);

    // Uses the exact sizes. The last processedSize of the batch may arrive after its result.
    auto accountCopied = [this](const CopyInfo &ci) {
        recordFileCopied(ci);
        if (ci.size != KIO::invalidFilesize) {
            m_processedSize += ci.size;
        }
        ++m_processedFiles;
    };
    // Copy what is left of the run one by one, and stop batching.
    auto fallBackToPerFile = [this, q, job, kiojob] {
        m_useBatchCopy = false;
        if (kiojob) {
            m_incomingMetaData += kiojob->metaData();
        }
        m_fileProcessedSize = 0;
        m_batchReported.clear();
        q->removeSubjob(job);
        Q_ASSERT(!q->hasSubjobs());
        state = STATE_COPYING_FILES;
        copyNextFile();
    };

    if (job->error()) {
        if (job->error() == ERR_USER_CANCELED) {
            // A cancel ends the whole job.
            q->Job::slotResult(job);
            return;
        }
        // The command failed, for example on a full disk. The files reported copied are done, the
        // others are copied one by one.
        QList<CopyInfo> retry;
        for (int i = 0; i < fileCount && i < filesToCopy.size(); ++i) {
            if (m_batchReported.contains(i)) {
                accountCopied(filesToCopy.at(i));
            } else {
                retry.append(filesToCopy.at(i));
            }
        }
        filesToCopy = retry + filesToCopy.mid(fileCount);
        fallBackToPerFile();
        return;
    }

    // A worker without the batch command succeeds without an answer, and has copied nothing.
    if (!kiojob || !m_batchAnswered) {
        fallBackToPerFile();
        return;
    }

    QList<CopyInfo> deferredFiles;
    for (int i = 0; i < fileCount && i < filesToCopy.size(); ++i) {
        const CopyInfo &ci = filesToCopy.at(i);
        if (m_batchDeferred.contains(i)) {
            // Copied one by one, which asks about a conflict or an error.
            deferredFiles.append(ci);
            deferredFiles.last().deferred = true;
        } else {
            accountCopied(ci);
        }
    }
    m_fileProcessedSize = 0;
    m_batchReported.clear();

    if (deferredFiles.isEmpty()) {
        filesToCopy.remove(0, fileCount);
    } else {
        filesToCopy = deferredFiles + filesToCopy.mid(fileCount);
    }
    if (kiojob) {
        m_incomingMetaData += kiojob->metaData();
    }
    q->removeSubjob(job);
    Q_ASSERT(!q->hasSubjobs());
    state = STATE_COPYING_FILES;
    copyNextFile();
}

void CopyJobPrivate::copyNextFile()
{
    Q_Q(CopyJob);
    bool bCopyFile = false;
    qCDebug(KIO_COPYJOB_DEBUG);

    bool isDestLocal = m_globalDest.isLocalFile();
    applyInvalidCharsAnswer();

    // Take the first file in the list
    QList<CopyInfo>::Iterator it = filesToCopy.begin();
    // The files under a skipped directory come off the total together. One answer of "skip" can
    // account for any number of them, and saying so one at a time is one signal, and one message
    // to whoever is drawing the progress, for every file.
    KIO::filesize_t skippedBytes = 0;
    // Is this URL on the skip list ?
    while (it != filesToCopy.end() && !bCopyFile) {
        const QString destFile = (*it).uDest.path();
        bCopyFile = !shouldSkip(destFile);
        if (!bCopyFile) {
            // Under a directory the user skipped: nobody will move it, but the job is done with it.
            ++m_skippedFiles;
            if ((*it).size != KIO::invalidFilesize) {
                skippedBytes += (*it).size;
            }
            it = filesToCopy.erase(it);
        }

        if (it != filesToCopy.end() && isDestLocal && isTooLargeForFat32((*it).size)) {
            const auto destFileSystem = globalDestFsType();
            if (destFileSystem == KFileSystemType::Fat) {
                q->setError(ERR_FILE_TOO_LARGE_FOR_FAT32);
                q->setErrorText((*it).uDest.toDisplayString());
                q->emitResult();
                return;
            }
        }
    }
    if (skippedBytes > 0) {
        dropFromByteTotal(skippedBytes);
    }

    if (bCopyFile) { // any file to create, finally ?
        // A run of local files goes to the worker in one batch command.
        if (tryBatchCopyFiles()) {
            return;
        }

        const KFileSystemType::Type destFileSystem = globalDestFsType();
        if (KIOPrivate::destinationDisallowsMsdosChars(m_globalDest, destFileSystem)) {
            if (handleMsdosFsQuirks(it, destFileSystem)) {
                return;
            }
        }

        processCopyNextFile(it, -1, NoSkipType);
    } else {
        // We're done
        qCDebug(KIO_COPYJOB_DEBUG) << "copyNextFile finished";
        slotReport(); // display final numbers, important if progress dialog stays up

        state = STATE_SETTING_DIR_ATTRIBUTES;
        m_directoriesCopiedIterator = m_directoriesCopied.cbegin();
        setNextDirAttribute();
    }
}

void CopyJobPrivate::processCopyNextFile(const QList<CopyInfo>::Iterator &it, int result, SkipType skipType)
{
    Q_Q(CopyJob);

    switch (result) {
    case Result_Cancel:
        q->setError(ERR_USER_CANCELED);
        q->emitResult();
        return;
    case KIO::Result_ReplaceAllInvalidChars:
        m_autoReplaceInvalidChars = true;
        Q_FALLTHROUGH();
    case KIO::Result_ReplaceInvalidChars:
        cleanMsdosDestFileName(it->uDest);
        break;
    case KIO::Result_AutoSkip:
        if (skipType == SkipInvalidChars) {
            m_autoSkipFilesWithInvalidChars = true;
        } else if (skipType == SkipFatSymlinks) {
            m_autoSkipFatSymlinks = true;
        }
        Q_FALLTHROUGH();
    case KIO::Result_Skip:
        // Move on the next file
        ++m_skippedFiles;
        dropFromByteTotal((*it).size);
        filesToCopy.erase(it);
        copyNextFile();
        return;
    default:
        break;
    }

    qCDebug(KIO_COPYJOB_DEBUG) << "preparing to copy" << (*it).uSource << (*it).size << m_freeSpace;
    if (!mayFit((*it).size)) {
        q->setError(ERR_DISK_FULL);
        q->emitResult();
        return;
    }

    const QUrl &uSource = (*it).uSource;
    const QUrl &uDest = (*it).uDest;
    // Do we set overwrite ?
    bool bOverwrite;
    const QString destFile = uDest.path();
    qCDebug(KIO_COPYJOB_DEBUG) << "copying" << destFile;
    if (uDest == uSource) {
        bOverwrite = false;
    } else {
        bOverwrite = shouldOverwriteFile(destFile);
    }

    // If source isn't local and target is local, we ignore the original permissions
    // Otherwise, files downloaded from HTTP end up with -r--r--r--
    int permissions = (*it).permissions;
    if (m_defaultPermissions || (m_ignoreSourcePermissions && uDest.isLocalFile())) {
        permissions = -1;
    }
    const JobFlags flags = bOverwrite ? Overwrite : DefaultFlags;

    m_bCurrentOperationIsLink = false;
    KIO::Job *newjob = nullptr;
    if (m_mode == CopyJob::Link) {
        // User requested that a symlink be made
        newjob = linkNextFile(uSource, uDest, flags);
        if (!newjob) {
            return;
        }
    } else if (!(*it).linkDest.isEmpty() && compareUrls(uSource, uDest))
    // Copying a symlink - only on the same protocol/host/etc. (#5601, downloading an FTP file through its link),
    {
        KIO::SimpleJob *newJob = KIO::symlink((*it).linkDest, uDest, flags | HideProgressInfo /*no GUI*/);
        newJob->setParentJob(q);
        newjob = newJob;
        qCDebug(KIO_COPYJOB_DEBUG) << "Linking target=" << (*it).linkDest << "link=" << uDest;
        m_currentSrcURL = QUrl::fromUserInput((*it).linkDest);
        m_currentDestURL = uDest;
        m_bURLDirty = true;
        // emit linking( this, (*it).linkDest, uDest );
        // Observer::self()->slotCopying( this, m_currentSrcURL, uDest ); // should be slotLinking perhaps
        m_bCurrentOperationIsLink = true;
        // NOTE: if we are moving stuff, the deletion of the source will be done in slotResultCopyingFiles
    } else if (m_mode == CopyJob::Move) { // Moving a file
        KIO::FileCopyJob *moveJob = KIO::file_move(uSource, uDest, permissions, flags | HideProgressInfo /*no GUI*/);
        moveJob->setParentJob(q);
        if (!flushFolder().isEmpty()) {
            KIO::keepSourceUntilFlushed(moveJob);
        }
        moveJob->setSourceSize((*it).size);
        moveJob->setModificationTime((*it).mtime); // #55804
        newjob = moveJob;
        qCDebug(KIO_COPYJOB_DEBUG) << "Moving" << uSource << "to" << uDest;
        // emit moving( this, uSource, uDest );
        m_currentSrcURL = uSource;
        m_currentDestURL = uDest;
        m_bURLDirty = true;
        // Observer::self()->slotMoving( this, uSource, uDest );
    } else { // Copying a file
        KIO::FileCopyJob *copyJob = KIO::file_copy(uSource, uDest, permissions, flags | HideProgressInfo /*no GUI*/);
#ifdef BUILD_TESTING
        ++s_fileCopyJobsStarted;
#endif
        copyJob->setParentJob(q); // in case of rename dialog
        copyJob->setSourceSize((*it).size);
        copyJob->setModificationTime((*it).mtime);
        newjob = copyJob;
        qCDebug(KIO_COPYJOB_DEBUG) << "Copying" << uSource << "to" << uDest;
        m_currentSrcURL = uSource;
        m_currentDestURL = uDest;
        m_bURLDirty = true;
    }

    // speed is computed locally
    QObject::disconnect(newjob, &KJob::speed, q, nullptr);
    m_fileInFlight = true;
    q->addSubjob(newjob);
    q->connect(newjob, &Job::processedSize, q, [this](KJob *job, qulonglong processedSize) {
        slotProcessedSize(job, processedSize);
    });
    q->connect(newjob, &Job::totalSize, q, [this](KJob *job, qulonglong totalSize) {
        slotTotalSize(job, totalSize);
    });
}

void CopyJobPrivate::deleteNextDir()
{
    Q_Q(CopyJob);
    if (m_mode == CopyJob::Move && !dirsToRemove.isEmpty()) { // some dirs to delete ?
        state = STATE_DELETING_DIRS;
        m_bURLDirty = true;
        // Take first dir to delete out of list - last ones first !
        QList<QUrl>::Iterator it = --dirsToRemove.end();
        SimpleJob *job = KIO::rmdir(*it);
        job->setParentJob(q);
        dirsToRemove.erase(it);
        q->addSubjob(job);
    } else {
        q->emitResult();
    }
}

void CopyJobPrivate::setNextDirAttribute()
{
    Q_Q(CopyJob);
    while (m_directoriesCopiedIterator != m_directoriesCopied.cend() && !(*m_directoriesCopiedIterator).mtime.isValid()) {
        ++m_directoriesCopiedIterator;
    }
    if (m_directoriesCopiedIterator != m_directoriesCopied.cend()) {
        const QUrl url = (*m_directoriesCopiedIterator).uDest;
        const QDateTime dt = (*m_directoriesCopiedIterator).mtime;
        ++m_directoriesCopiedIterator;

        KIO::SimpleJob *job = KIO::setModificationTime(url, dt);
        job->setParentJob(q);
        q->addSubjob(job);
    } else {
        flushDestination();
    }
}

// The local folder that a flush of the destination covers, or an empty URL when the destination has
// no local path. A move keeps its sources only when there is such a folder.
QUrl CopyJobPrivate::flushFolder() const
{
    QUrl folder = m_globalDest.isLocalFile() ? m_globalDest : m_globalDestTarget;
    if (!folder.isLocalFile()) {
        return QUrl();
    }
    if (m_globalDestinationState != DEST_IS_DIR || m_asMethod) {
        folder = folder.adjusted(QUrl::RemoveFilename | QUrl::StripTrailingSlash);
    }
    return folder;
}

// The file worker sets flush-destination after a copy to a removable device.
bool CopyJobPrivate::needsFlush() const
{
    return !m_bOnlyRenames && !flushFolder().isEmpty() && m_incomingMetaData.value(QStringLiteral("flush-destination")) == QLatin1String("true");
}

KIO::SimpleJob *CopyJobPrivate::createFlushJob() const
{
    const QUrl folder = flushFolder();
    QByteArray packedArgs;
    QDataStream stream(&packedArgs, QIODevice::WriteOnly);
    stream << int(3) << folder.toLocalFile();
    return KIO::special(folder, packedArgs, KIO::HideProgressInfo);
}

// Files copied to a removable device are written to it before the job ends, so that the device can
// be unplugged then. This also holds for a job that ends with an error.
bool CopyJobPrivate::startFlush()
{
    Q_Q(CopyJob);
    if (m_flushStarted || !needsFlush()) {
        return false;
    }
    m_flushStarted = true;
    state = STATE_FLUSHING;
    SimpleJob *job = createFlushJob();
    job->setParentJob(q);
    QObject::connect(job, &KJob::infoMessage, q, [q](KJob *, const QString &message) {
        Q_EMIT q->infoMessage(q, message);
    });
    q->addSubjob(job);
    return true;
}

void CopyJobPrivate::flushDestination()
{
    if (!startFlush()) {
        deleteKeptSources();
    }
}

// A killed job cannot wait for the flush, so the flush runs on its own, and the sources of the moved
// files are deleted once it succeeds.
void CopyJobPrivate::flushAfterKill()
{
    if (state == STATE_DELETING_DIRS) {
        return;
    }
    const QList<KeptSource> sources = std::exchange(m_keptSources, {});
    if (state == STATE_DELETING_SOURCES) {
        deleteKeptSourcesDetached(sources);
        return;
    }
    if (!needsFlush()) {
        return;
    }
    SimpleJob *job = createFlushJob();
    QObject::connect(job, &KJob::result, job, [sources](KJob *flushJob) {
        if (!flushJob->error()) {
            deleteKeptSourcesDetached(sources);
        }
    });
}

// Deletes the unchanged sources one by one without a CopyJob, then reports them as removed.
void CopyJobPrivate::deleteKeptSourcesDetached(QList<KeptSource> sources, QList<QUrl> deleted)
{
    if (sources.isEmpty()) {
#ifdef WITH_QTDBUS
        if (!deleted.isEmpty()) {
            org::kde::KDirNotify::emitFilesRemoved(deleted);
        }
#endif
        return;
    }
    const CopyInfo info = sources.takeFirst().info;
    KIO::StatJob *statJob = statKeptSource(info.uSource);
    QObject::connect(statJob, &KJob::result, statJob, [info, sources, deleted, statJob]() mutable {
        if (statJob->error() || sourceChangedSinceCopy(info, statJob->statResult())) {
            deleteKeptSourcesDetached(std::move(sources), std::move(deleted));
            return;
        }
        KIO::SimpleJob *deleteJob = KIO::file_delete(info.uSource, KIO::HideProgressInfo);
        QObject::connect(deleteJob, &KJob::result, deleteJob, [info, sources, deleted](KJob *job) mutable {
            if (!job->error()) {
                deleted.append(info.uSource);
            }
            deleteKeptSourcesDetached(std::move(sources), std::move(deleted));
        });
    });
}

// Ends the job with the error of job, a subjob of the copy phase.
void CopyJobPrivate::finishWithError(KJob *job)
{
    Q_Q(CopyJob);
    q->removeSubjob(job);
    q->setError(job->error());
    q->setErrorText(job->errorText());
    q->emitResult();
}

void CopyJobPrivate::slotResultFlushing(KJob *job)
{
    Q_Q(CopyJob);
    q->removeSubjob(job);
    if (job->error()) {
        // The copied data may not have reached the device, so the moved files keep their sources.
        finishKeepingSources(job);
        return;
    }
    deleteKeptSources();
}

// Ends the job with the error of job, unless an error already stopped it. The sources still in
// m_keptSources stay in place.
void CopyJobPrivate::finishKeepingSources(KJob *job)
{
    Q_Q(CopyJob);
    if (!q->error()) {
        q->setError(job->error());
        q->setErrorText(job->errorText());
    }
    q->emitResult();
}

// Records a copied or moved file for the undo feature, and reports a move to the views.
void CopyJobPrivate::reportFileDone(const CopyInfo &info, const QUrl &finalUrl)
{
    Q_Q(CopyJob);
    Q_EMIT q->copyingDone(q, info.uSource, finalUrl, info.mtime, false, false);
    if (m_mode == CopyJob::Move) {
#ifdef WITH_QTDBUS
        org::kde::KDirNotify::emitFileMoved(info.uSource, finalUrl);
#endif
    }
    m_successSrcList.append(info.uSource);
}

void CopyJobPrivate::deleteKeptSources()
{
    Q_Q(CopyJob);
    if (m_keptSources.isEmpty()) {
        // After an error, the source folders may still hold files that were not copied.
        if (q->error()) {
            q->emitResult();
        } else {
            deleteNextDir();
        }
        return;
    }
    // The source is deleted only when it has not changed since its copy, which may be long before
    // the flush.
    state = STATE_DELETING_SOURCES;
    m_bURLDirty = true;
    KIO::StatJob *job = statKeptSource(m_keptSources.constFirst().info.uSource);
    job->setParentJob(q);
    q->addSubjob(job);
}

void CopyJobPrivate::slotResultDeletingSources(KJob *job)
{
    Q_Q(CopyJob);
    q->removeSubjob(job);
    auto *statJob = qobject_cast<KIO::StatJob *>(job);
    if (!statJob) {
        // The delete of the first kept source
        if (job->error()) {
            finishKeepingSources(job);
            return;
        }
        const KeptSource kept = m_keptSources.takeFirst();
        reportFileDone(kept.info, kept.finalUrl);
        deleteKeptSources();
        return;
    }
    if (job->error() == KIO::ERR_DOES_NOT_EXIST) {
        // Nothing left to delete
        const KeptSource kept = m_keptSources.takeFirst();
        reportFileDone(kept.info, kept.finalUrl);
        deleteKeptSources();
        return;
    }
    if (job->error()) {
        finishKeepingSources(job);
        return;
    }

    const CopyInfo &info = m_keptSources.constFirst().info;
    if (sourceChangedSinceCopy(info, statJob->statResult())) {
        Q_EMIT q->warning(q, i18n("%1 changed after it was copied, so it was not deleted.", info.uSource.toDisplayString(QUrl::PreferLocalFile)));
        m_keptSources.removeFirst();
        deleteKeptSources();
        return;
    }

    KIO::SimpleJob *deleteJob = KIO::file_delete(info.uSource, KIO::HideProgressInfo);
    deleteJob->setParentJob(q);
    q->addSubjob(deleteJob);
}

void CopyJob::emitResult()
{
    Q_D(CopyJob);
    if (error() && d->startFlush()) {
        return;
    }
    if (d->m_reportTimer) {
        d->m_reportTimer->stop();
    }
    // Before we go, tell the world about the changes that were made.
    // Even if some error made us abort midway, we might still have done
    // part of the job so we better update the views! (#118583)
    if (!d->m_bOnlyRenames) {
        // If only renaming happened, KDirNotify::FileRenamed was emitted by the rename jobs
        QUrl url(d->m_globalDest);
        if (d->m_globalDestinationState != DEST_IS_DIR || d->m_asMethod) {
            url = url.adjusted(QUrl::RemoveFilename | QUrl::StripTrailingSlash);
        }
        qCDebug(KIO_COPYJOB_DEBUG) << "KDirNotify'ing FilesAdded" << url;
#ifdef WITH_QTDBUS
        org::kde::KDirNotify::emitFilesAdded(url);
#endif

        if (d->m_mode == CopyJob::Move && !d->m_successSrcList.isEmpty()) {
            qCDebug(KIO_COPYJOB_DEBUG) << "KDirNotify'ing FilesRemoved" << d->m_successSrcList;
#ifdef WITH_QTDBUS
            org::kde::KDirNotify::emitFilesRemoved(d->m_successSrcList);
#endif
        }
    }
#ifndef WITH_QTDBUS
    const auto isTrashUrl = [](const QUrl &url) {
        return url.scheme() == QLatin1String("trash");
    };
    const bool trashDirChanged =
        isTrashUrl(d->m_globalDest) || (d->m_mode == CopyJob::Move && std::any_of(d->m_successSrcList.cbegin(), d->m_successSrcList.cend(), isTrashUrl));
    if (trashDirChanged) {
        KCoreDirLister().updateDirectory(QUrl(QStringLiteral("trash:/")));
    }
#endif

    // Re-enable watching on the dirs that held the deleted/moved files
    if (d->m_mode == CopyJob::Move) {
        for (const auto &dir : d->m_parentDirs) {
            KDirWatch::self()->restartDirScan(dir);
#ifndef WITH_QTDBUS
            KDirWatch::self()->setDirty(dir);
#endif
        }
    }
    Job::emitResult();
}

void CopyJobPrivate::slotProcessedSize(KJob *, qulonglong data_size)
{
    Q_Q(CopyJob);
    qCDebug(KIO_COPYJOB_DEBUG) << data_size;
    m_fileProcessedSize = data_size;

    if (m_processedSize + m_fileProcessedSize > m_totalSize) {
        // Example: download any attachment from bugs.kde.org
        m_totalSize = m_processedSize + m_fileProcessedSize;
        qCDebug(KIO_COPYJOB_DEBUG) << "Adjusting m_totalSize to" << m_totalSize;
        q->setTotalAmount(KJob::Bytes, m_totalSize); // safety
    }

    const auto processed = m_fileProcessedSize + m_processedSize;
    const auto elapsed = m_speedMeasurementTimer.elapsed();
    if (m_speedMeasurementPoints.size() == 0) {
        m_speedMeasurementPoints.enqueue({elapsed, processed});
    } else {
        const auto headMeasurementPoint = m_speedMeasurementPoints.head();
        if ((m_speedMeasurementTimer.elapsed() - headMeasurementPoint.elapsedTime) >= 1000) {
            if (m_speedMeasurementPoints.size() >= 8) {
                m_speedMeasurementPoints.dequeue();
            }

            q->emitSpeed(1000 * (processed - headMeasurementPoint.processedSize) / (elapsed - headMeasurementPoint.elapsedTime));

            m_speedMeasurementPoints.enqueue({elapsed, processed});
        }
    }

    qCDebug(KIO_COPYJOB_DEBUG) << "emit processedSize" << (unsigned long)(m_processedSize + m_fileProcessedSize);
}

void CopyJobPrivate::slotTotalSize(KJob *, qulonglong size)
{
    Q_Q(CopyJob);
    qCDebug(KIO_COPYJOB_DEBUG) << size;
    // Special case for copying a single file
    // This is because some protocols don't implement stat properly
    // (e.g. HTTP), and don't give us a size in some cases (redirection)
    // so we'd rather rely on the size given for the transfer
    if (m_bSingleFileCopy && size != m_totalSize) {
        qCDebug(KIO_COPYJOB_DEBUG) << "slotTotalSize: updating totalsize to" << size;
        m_totalSize = size;
        q->setTotalAmount(KJob::Bytes, size);
    }
}

void CopyJobPrivate::slotResultDeletingDirs(KJob *job)
{
    Q_Q(CopyJob);
    if (job->error()) {
        // Couldn't remove directory. Well, perhaps it's not empty
        // because the user pressed Skip for a given file in it.
        // Let's not display "Could not remove dir ..." for each of those dir !
    } else {
        m_successSrcList.append(static_cast<KIO::SimpleJob *>(job)->url());
    }
    q->removeSubjob(job);
    Q_ASSERT(!q->hasSubjobs());
    deleteNextDir();
}

void CopyJobPrivate::slotResultSettingDirAttributes(KJob *job)
{
    Q_Q(CopyJob);
    if (job->error()) {
        // Couldn't set directory attributes. Ignore the error, it can happen
        // with inferior file systems like VFAT.
        // Let's not display warnings for each dir like "cp -a" does.
    }
    q->removeSubjob(job);
    Q_ASSERT(!q->hasSubjobs());
    setNextDirAttribute();
}

void CopyJobPrivate::directRenamingFailed(const QUrl &dest)
{
    Q_Q(CopyJob);

    qCDebug(KIO_COPYJOB_DEBUG) << "Couldn't rename" << m_currentSrcURL << "to" << dest << ", reverting to normal way, starting with stat";
    qCDebug(KIO_COPYJOB_DEBUG) << "KIO::stat on" << m_currentSrcURL;

    KIO::Job *job = KIO::stat(m_currentSrcURL, KIO::HideProgressInfo);
    state = STATE_STATING;
    q->addSubjob(job);
    m_bOnlyRenames = false;
}

// We were trying to do a direct renaming, before even stat'ing
void CopyJobPrivate::slotResultRenaming(KJob *job)
{
    Q_Q(CopyJob);
    int err = job->error();
    const QString errText = job->errorText();
    // Merge metadata from subjob
    KIO::Job *kiojob = qobject_cast<KIO::Job *>(job);
    Q_ASSERT(kiojob);
    m_incomingMetaData += kiojob->metaData();
    q->removeSubjob(job);
    Q_ASSERT(!q->hasSubjobs());
    // Determine dest again
    QUrl dest = m_dest;
    if (destinationState == DEST_IS_DIR && !m_asMethod) {
        dest = addPathToUrl(dest, m_currentSrcURL.fileName());
    }
    auto *askUserActionInterface = KIO::delegateExtension<KIO::AskUserActionInterface *>(q);

    if (err) {
        // This code is similar to CopyJobPrivate::slotResultErrorCopyingFiles
        // but here it's about the base src url being moved/renamed
        // (m_currentSrcURL) and its dest (m_dest), not about a single file.
        // It also means we already stated the dest, here.
        // On the other hand we haven't stated the src yet (we skipped doing it
        // to save time, since it's not necessary to rename directly!)...

        // Existing dest?
        if (err == ERR_DIR_ALREADY_EXIST || err == ERR_FILE_ALREADY_EXIST || err == ERR_IDENTICAL_FILES) {
            // Should we skip automatically? Also skip when moving onto itself.
            bool isDir = (err == ERR_DIR_ALREADY_EXIST); // ## technically, isDir means "source is dir", not "dest is dir" #######
            if ((isDir && m_bAutoSkipDirs) || (!isDir && m_bAutoSkipFiles) || (m_mode == CopyJob::CopyMode::Move && m_currentSrcURL == dest)) {
                // Move on to next source url
                ++m_skippedFiles;
                skipSrc(isDir);
                return;
            } else if ((isDir && m_bOverwriteAllDirs) || (!isDir && m_bOverwriteAllFiles)) {
                ; // nothing to do, stat+copy+del will overwrite
            } else if ((isDir && m_bAutoRenameDirs) || (!isDir && m_bAutoRenameFiles)) {
                QUrl destDirectory = m_currentDestURL.adjusted(QUrl::RemoveFilename | QUrl::StripTrailingSlash); // m_currendDestURL includes filename
                const QString newName = KFileUtils::suggestName(destDirectory, m_currentDestURL.fileName());

                m_dest = destDirectory;
                m_dest.setPath(Utils::concatPaths(m_dest.path(), newName));
                Q_EMIT q->renamed(q, dest, m_dest);
                KIO::Job *job = KIO::stat(m_dest, StatJob::DestinationSide, KIO::StatDefaultDetails, KIO::HideProgressInfo);
                state = STATE_STATING;
                destinationState = DEST_NOT_STATED;
                q->addSubjob(job);
                return;
            } else if (askUserActionInterface) {
                // we lack mtime info for both the src (not stated)
                // and the dest (stated but this info wasn't stored)
                // Let's do it for local files, at least
                KIO::filesize_t sizeSrc = KIO::invalidFilesize;
                KIO::filesize_t sizeDest = KIO::invalidFilesize;
                QDateTime ctimeSrc;
                QDateTime ctimeDest;
                QDateTime mtimeSrc;
                QDateTime mtimeDest;

                bool destIsDir = err == ERR_DIR_ALREADY_EXIST;

                // ## TODO we need to stat the source using KIO::stat
                // so that this code is properly network-transparent.

                if (m_currentSrcURL.isLocalFile()) {
                    QFileInfo info(m_currentSrcURL.toLocalFile());
                    if (info.exists()) {
                        sizeSrc = info.size();
                        ctimeSrc = info.birthTime();
                        mtimeSrc = info.lastModified();
                        isDir = info.isDir();
                    }
                }
                if (dest.isLocalFile()) {
                    QFileInfo destInfo(dest.toLocalFile());
                    if (destInfo.exists()) {
                        sizeDest = destInfo.size();
                        ctimeDest = destInfo.birthTime();
                        mtimeDest = destInfo.lastModified();
                        destIsDir = destInfo.isDir();
                    }
                }

                // If src==dest, use "overwrite-itself"
                RenameDialog_Options options = (m_currentSrcURL == dest) ? RenameDialog_OverwriteItself : RenameDialog_Overwrite;
                if (!isDir && destIsDir) {
                    // We can't overwrite a dir with a file.
                    options = RenameDialog_Options();
                }

                if (m_srcList.count() > 1) {
                    options |= RenameDialog_Options(RenameDialog_MultipleItems | RenameDialog_Skip);
                }

                if (destIsDir) {
                    options |= RenameDialog_DestIsDirectory;
                }

                slotReport();
                if (m_reportTimer) {
                    m_reportTimer->stop();
                }

                RenameDialog_Result r;
                if (m_bOverwriteWhenOlder && mtimeSrc.isValid() && mtimeDest.isValid()) {
                    if (mtimeSrc > mtimeDest) {
                        qCDebug(KIO_COPYJOB_DEBUG) << "dest is older, overwriting" << dest;
                        r = Result_Overwrite;
                    } else {
                        qCDebug(KIO_COPYJOB_DEBUG) << "dest is newer, skipping" << dest;
                        r = Result_Skip;
                    }

                    processDirectRenamingConflictResult(r, isDir, destIsDir, mtimeSrc, mtimeDest, dest, QUrl{});
                    return;
                } else {
                    auto renameSignal = &KIO::AskUserActionInterface::askUserRenameResult;
                    QObject::connect(askUserActionInterface, renameSignal, q, [=, this](RenameDialog_Result result, const QUrl &newUrl, KJob *parentJob) {
                        Q_ASSERT(parentJob == q);
                        // Only receive askUserRenameResult once per rename dialog
                        QObject::disconnect(askUserActionInterface, renameSignal, q, nullptr);

                        processDirectRenamingConflictResult(result, isDir, destIsDir, mtimeSrc, mtimeDest, dest, newUrl);
                    });

                    const QString title = err != ERR_DIR_ALREADY_EXIST ? i18n("File Already Exists") : i18n("Already Exists as Folder");

                    /* clang-format off */
                    askUserActionInterface->askUserRename(q, title,
                                                          m_currentSrcURL, dest,
                                                          options,
                                                          sizeSrc, sizeDest,
                                                          ctimeSrc, ctimeDest,
                                                          mtimeSrc, mtimeDest);
                    /* clang-format on */

                    return;
                }
            } else if (err != KIO::ERR_UNSUPPORTED_ACTION) {
                // Dest already exists, and job is not interactive -> abort with error
                q->setError(err);
                q->setErrorText(errText);
                q->emitResult();
                return;
            }
        } else if (err != KIO::ERR_UNSUPPORTED_ACTION) {
            qCDebug(KIO_COPYJOB_DEBUG) << "Couldn't rename" << m_currentSrcURL << "to" << dest << ", aborting";
            q->setError(err);
            q->setErrorText(errText);
            q->emitResult();
            return;
        }

        directRenamingFailed(dest);
        return;
    }

    // No error
    qCDebug(KIO_COPYJOB_DEBUG) << "Renaming succeeded, move on";
    ++m_processedFiles;
    // Emit copyingDone for FileUndoManager to remember what we did.
    // Use resolved URL m_currentSrcURL since that's what we just used for renaming. See bug 391606 and kio_desktop's testTrashAndUndo().
    const bool srcIsDir = false; // # TODO: we just don't know, since we never stat'ed it
    Q_EMIT q->copyingDone(q, m_currentSrcURL, finalDestUrl(m_currentSrcURL, dest), QDateTime() /*mtime unknown, and not needed*/, srcIsDir, true);
    m_successSrcList.append(*m_currentStatSrc);
    statNextSrc();
}

void CopyJobPrivate::processDirectRenamingConflictResult(RenameDialog_Result result,
                                                         bool srcIsDir,
                                                         bool destIsDir,
                                                         const QDateTime &mtimeSrc,
                                                         const QDateTime &mtimeDest,
                                                         const QUrl &dest,
                                                         const QUrl &newUrl)
{
    Q_Q(CopyJob);

    if (m_reportTimer) {
        m_reportTimer->start(s_reportTimeout);
    }

    if (result == Result_OverwriteWhenOlder) {
        m_bOverwriteWhenOlder = true;
        if (mtimeSrc > mtimeDest) {
            qCDebug(KIO_COPYJOB_DEBUG) << "dest is older, overwriting" << dest;
            result = Result_Overwrite;
        } else {
            qCDebug(KIO_COPYJOB_DEBUG) << "dest is newer, skipping" << dest;
            result = Result_Skip;
        }
    }

    switch (result) {
    case Result_Cancel: {
        q->setError(ERR_USER_CANCELED);
        q->emitResult();
        return;
    }
    case Result_AutoRename:
        if (srcIsDir) {
            m_bAutoRenameDirs = true;
        } else {
            m_bAutoRenameFiles = true;
        }
        // fall through
        Q_FALLTHROUGH();
    case Result_Rename: {
        // Set m_dest to the chosen destination
        // This is only for this src url; the next one will revert to m_globalDest
        m_dest = newUrl;
        Q_EMIT q->renamed(q, dest, m_dest); // For e.g. KPropertiesDialog
        KIO::Job *job = KIO::stat(m_dest, StatJob::DestinationSide, KIO::StatDefaultDetails, KIO::HideProgressInfo);
        state = STATE_STATING;
        destinationState = DEST_NOT_STATED;
        q->addSubjob(job);
        return;
    }
    case Result_AutoSkip:
        if (srcIsDir) {
            m_bAutoSkipDirs = true;
        } else {
            m_bAutoSkipFiles = true;
        }
        // fall through
        Q_FALLTHROUGH();
    case Result_Skip:
        // Move on to next url
        ++m_skippedFiles;
        skipSrc(srcIsDir);
        return;
    case Result_OverwriteAll:
        if (destIsDir) {
            m_bOverwriteAllDirs = true;
        } else {
            m_bOverwriteAllFiles = true;
        }
        break;
    case Result_Overwrite:
        // Add to overwrite list
        // Note that we add dest, not m_dest.
        // This ensures that when moving several urls into a dir (m_dest),
        // we only overwrite for the current one, not for all.
        // When renaming a single file (m_asMethod), it makes no difference.
        qCDebug(KIO_COPYJOB_DEBUG) << "adding to overwrite list: " << dest.path();
        m_overwriteList.insert(dest.path());
        break;
    default:
        // Q_ASSERT( 0 );
        break;
    }

    directRenamingFailed(dest);
}

void CopyJob::slotResult(KJob *job)
{
    Q_D(CopyJob);
    qCDebug(KIO_COPYJOB_DEBUG) << "d->state=" << (int)d->state;
    // In each case, what we have to do is :
    // 1 - check for errors and treat them
    // 2 - removeSubjob(job);
    // 3 - decide what to do next

    switch (d->state) {
    case STATE_STATING: // We were trying to stat a src url or the dest
        d->slotResultStating(job);
        break;
    case STATE_RENAMING: { // We were trying to do a direct renaming, before even stat'ing
        d->slotResultRenaming(job);
        break;
    }
    case STATE_TRASHING_BATCH:
        d->slotResultTrashingBatch(job);
        break;
    case STATE_LISTING: // recursive listing finished
        qCDebug(KIO_COPYJOB_DEBUG) << "totalSize:" << (unsigned int)d->m_totalSize << "filesToCopy:" << d->filesToCopy.count()
                                   << "dirsToCopy:" << d->dirsToCopy.count();
        // Was there an error ?
        if (job->error()) {
            Job::slotResult(job); // will set the error and emit result(this)
            return;
        }

        removeSubjob(job);
        Q_ASSERT(!hasSubjobs());

        d->statNextSrc();
        break;
    case STATE_CREATING_DIRS:
        d->slotResultCreatingDirs(job);
        break;
    case STATE_CONFLICT_CREATING_DIRS:
        d->slotResultConflictCreatingDirs(job);
        break;
    case STATE_COPYING_FILES:
        d->slotResultCopyingFiles(job);
        break;
    case STATE_COPYING_FILES_BATCH:
        d->slotResultCopyingBatch(job);
        break;
    case STATE_CONFLICT_COPYING_FILES:
        d->slotResultErrorCopyingFiles(job);
        break;
    case STATE_DELETING_DIRS:
        d->slotResultDeletingDirs(job);
        break;
    case STATE_SETTING_DIR_ATTRIBUTES:
        d->slotResultSettingDirAttributes(job);
        break;
    case STATE_FLUSHING:
        d->slotResultFlushing(job);
        break;
    case STATE_DELETING_SOURCES:
        d->slotResultDeletingSources(job);
        break;
    default:
        Q_ASSERT(0);
    }
}

void KIO::CopyJob::setDefaultPermissions(bool b)
{
    d_func()->m_defaultPermissions = b;
}

KIO::CopyJob::CopyMode KIO::CopyJob::operationMode() const
{
    return d_func()->m_mode;
}

void KIO::CopyJob::setAutoSkip(bool autoSkip)
{
    d_func()->m_bAutoSkipFiles = autoSkip;
    d_func()->m_bAutoSkipDirs = autoSkip;
}

void KIO::CopyJob::setAutoRename(bool autoRename)
{
    d_func()->m_bAutoRenameFiles = autoRename;
    d_func()->m_bAutoRenameDirs = autoRename;
}

void KIO::CopyJob::setWriteIntoExistingDirectories(bool overwriteAll) // #65926
{
    d_func()->m_bOverwriteAllDirs = overwriteAll;
}

CopyJob *KIO::copy(const QUrl &src, const QUrl &dest, JobFlags flags)
{
    qCDebug(KIO_COPYJOB_DEBUG) << "src=" << src << "dest=" << dest;
    QList<QUrl> srcList;
    srcList.append(src);
    return CopyJobPrivate::newJob(srcList, dest, CopyJob::Copy, false, flags);
}

CopyJob *KIO::copyAs(const QUrl &src, const QUrl &dest, JobFlags flags)
{
    qCDebug(KIO_COPYJOB_DEBUG) << "src=" << src << "dest=" << dest;
    QList<QUrl> srcList;
    srcList.append(src);
    return CopyJobPrivate::newJob(srcList, dest, CopyJob::Copy, true, flags);
}

CopyJob *KIO::copy(const QList<QUrl> &src, const QUrl &dest, JobFlags flags)
{
    qCDebug(KIO_COPYJOB_DEBUG) << src << dest;
    return CopyJobPrivate::newJob(src, dest, CopyJob::Copy, false, flags);
}

CopyJob *KIO::move(const QUrl &src, const QUrl &dest, JobFlags flags)
{
    qCDebug(KIO_COPYJOB_DEBUG) << src << dest;
    QList<QUrl> srcList;
    srcList.append(src);
    CopyJob *job = CopyJobPrivate::newJob(srcList, dest, CopyJob::Move, false, flags);
    if (job->uiDelegateExtension()) {
        job->uiDelegateExtension()->createClipboardUpdater(job, JobUiDelegateExtension::UpdateContent);
    }
    return job;
}

CopyJob *KIO::moveAs(const QUrl &src, const QUrl &dest, JobFlags flags)
{
    qCDebug(KIO_COPYJOB_DEBUG) << src << dest;
    QList<QUrl> srcList;
    srcList.append(src);
    CopyJob *job = CopyJobPrivate::newJob(srcList, dest, CopyJob::Move, true, flags);
    if (job->uiDelegateExtension()) {
        job->uiDelegateExtension()->createClipboardUpdater(job, JobUiDelegateExtension::UpdateContent);
    }
    return job;
}

CopyJob *KIO::move(const QList<QUrl> &src, const QUrl &dest, JobFlags flags)
{
    qCDebug(KIO_COPYJOB_DEBUG) << src << dest;
    CopyJob *job = CopyJobPrivate::newJob(src, dest, CopyJob::Move, false, flags);
    if (job->uiDelegateExtension()) {
        job->uiDelegateExtension()->createClipboardUpdater(job, JobUiDelegateExtension::UpdateContent);
    }
    return job;
}

CopyJob *KIO::link(const QUrl &src, const QUrl &destDir, JobFlags flags)
{
    QList<QUrl> srcList;
    srcList.append(src);
    return CopyJobPrivate::newJob(srcList, destDir, CopyJob::Link, false, flags);
}

CopyJob *KIO::link(const QList<QUrl> &srcList, const QUrl &destDir, JobFlags flags)
{
    return CopyJobPrivate::newJob(srcList, destDir, CopyJob::Link, false, flags);
}

CopyJob *KIO::linkAs(const QUrl &src, const QUrl &destDir, JobFlags flags)
{
    QList<QUrl> srcList;
    srcList.append(src);
    return CopyJobPrivate::newJob(srcList, destDir, CopyJob::Link, true, flags);
}

CopyJob *KIO::trash(const QUrl &src, JobFlags flags)
{
    QList<QUrl> srcList;
    srcList.append(src);
    return CopyJobPrivate::newJob(srcList, QUrl(QStringLiteral("trash:/")), CopyJob::Move, false, flags);
}

CopyJob *KIO::trash(const QList<QUrl> &srcList, JobFlags flags)
{
    return CopyJobPrivate::newJob(srcList, QUrl(QStringLiteral("trash:/")), CopyJob::Move, false, flags);
}

#include "moc_copyjob.cpp"
