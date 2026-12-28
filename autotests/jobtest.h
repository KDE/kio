/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2004 David Faure <faure@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#ifndef JOBTEST_H
#define JOBTEST_H

#include <kio/udsentry.h>
#include <kiocore_export.h>

#include <QObject>
#include <QString>

#ifdef FAULTFS_EXECUTABLE
#include "faultfsmount.h"
#endif

namespace KIO
{
class Job;
}

class KJob;

class JobTest : public QObject
{
    Q_OBJECT

public:
    JobTest()
    {
    }

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    // Local tests (kio_file only)
    void storedGet();
    void put();
    void putPermissionKept();
    void setModificationTimeKeepsMillisecondsAndAccessTime();
    void setModificationTimeOfMissingFileFails();
    void putKeepsAccessTime();
    void putReportsRemovableDestination_data();
    void putReportsRemovableDestination();
    void fileCopyReportsRemovableDestination_data();
    void fileCopyReportsRemovableDestination();
    void flushRemovableFolder_data();
    void flushRemovableFolder();
    void storedPut();
    void storedPutIODevice();
    void storedPutIODeviceFile();
    void storedPutIODeviceTempFile();
    void storedPutIODeviceFastDevice();
    void storedPutIODeviceSlowDevice();
    void storedPutIODeviceSlowDeviceBigChunk();
    void asyncStoredPutReadyReadAfterFinish();
    void copyFileToSamePartition();
    void fileSystemFreeSpace();
    void copyFolderFlushesRemovableDestination_data();
    void copyFolderFlushesRemovableDestination();
    void copyStoppedByErrorFlushesRemovableDestination_data();
    void copyStoppedByErrorFlushesRemovableDestination();
    void killedMoveFlushesRemovableDestination();
    void moveToTargetUrlFlushesRemovableDestination();
    void copyLargeFileWithWritebackWindow();
    void writebackWindowKeepsFileStartCached();
    void putLargeFileWithWritebackWindow_data();
    void putLargeFileWithWritebackWindow();
    void copyFileToSetgidDirectory_data();
    void copyFileToSetgidDirectory();
    void copyFilePreservesAcl();
    void copyFileWithItsOwnModeDropsAcl();
    void testCopyFilePermissionsToSamePartition();
    void testMkdirPermissionsAndOwnership();
    void copyDirectoryToSamePartition();
    void copyDirectoryKeepsUserXattrs();
    void moveDirectoryToOtherPartitionKeepsUserXattrs();
    void copyDirectoryToExistingDirectory();
    void copyDirectoryWithOverwriteCreatesNewSubdirs();
    void copyDirectoryListedWithoutItsParent();
    void copyDirectoryToExistingSymlinkedDirectory();
    void copyFileToOtherPartition();
    void copyDirectoryToOtherPartition();
    void copyRelativeSymlinkToSamePartition();
    void copyAbsoluteSymlinkToOtherPartition();
    void copyFolderWithUnaccessibleSubfolder();
    void copyDataUrl();
    void suspendFileCopy();
    void suspendCopy();
    void listRecursive();
    void listRecursiveExcludeDots();
    void listRecursiveEntersFoldersOnly();
    void listRecursiveExcludeDotsHiddenToggle();
    void multipleListRecursive();
    void listFile();
    void killJob();
    void killJobBeforeStart();
    void deleteJobBeforeStart();
    void directorySize();
    void directorySizeOnDisk();
    void directorySizeError();
    void moveFileToSamePartition();
    void moveDirectoryToSamePartition();
    void moveDirectoryIntoItself();
    void moveFileToOtherPartition();
    void moveSymlinkToOtherPartition();
    void moveDirectoryToOtherPartition();
    void moveFileNoPermissions();
    void moveDirectoryNoPermissions();
    void moveDirectoryToReadonlyFilesystem_data();
    void moveDirectoryToReadonlyFilesystem();
    void deleteFile();
    void deleteDirectory();
    void deleteSymlink();
    void deleteManyDirs();
    void deleteManyFilesIndependently();
    void deleteManyFilesTogether();
    void rmdirEmpty();
    void rmdirNotEmpty();
    void stat();
    void statLocalhostHost_data();
    void statLocalhostHost();
    void listLocalhostHost_data();
    void listLocalhostHost();
    void statDetailsBasic();
    void statDetailsBasicSetDetails();
    void statWithInode();
#ifndef Q_OS_WIN
    void statSymlink();
    void statTimeResolution();
#endif
    void mostLocalUrl();
    void mostLocalUrlHttp();
    void chmodFile();
    void chmodFileSetAcl();
#ifdef Q_OS_UNIX
    void chmodSticky();
#endif
    void chmodFileError();
    void mimeType();
    void mimeTypeError();
    void calculateRemainingSeconds();
    void moveFileDestAlreadyExists_data();
    void moveFileDestAlreadyExists();
    void movePercentStaysInRange();
    void moveSkippedAndListedTotals();
    void moveRenameOnlyPercentClimbs();
    void copyPercentExcludesTheFileInHand();
    void moveFileSkippedWhileCopying();
    void copyFileAutoSkippedWhileCopying();
    void copySkippedDirectoryDropsItsBytes();
    void copyFileDestAlreadyExists_data();
    void copyFileDestAlreadyExists();
    void moveDestAlreadyExistsAutoRename_data();
    void moveDestAlreadyExistsAutoRename();

    void copyDirectoryAlreadyExistsSkip();
    void copyFileAlreadyExistsRename();

    void safeOverwrite();
    void safeOverwrite_data();
    void overwriteOlderFiles();
    void overwriteOlderFiles_data();
    void moveAndOverwrite();
    void moveOntoItself_data();
    void moveOntoItself();
    void moveOverSymlinkToSelf();
    void copyFileOntoTakenName();
    void createSymlink();
    void createSymlinkTargetDirDoesntExist();
    void createSymlinkAsShouldSucceed();
    void createSymlinkAsShouldFailDirectoryExists();
    void createSymlinkAsShouldFailFileExists();
    void createSymlinkWithOverwriteShouldWork();
    void createSymlinkWithOverwriteReplacesFileButNotDir();
    void createBrokenSymlink();

    void cancelCopyAndCleanDest();
    void cancelCopyAndCleanDest_data();

    void renameFileWithNoUDSACCESS();
    void renameOntoExistingFileKeepsIt();
    void renameDirOntoEmptyDirKeepsIt();
    void renameMissingSourceFails();
    void statWithNanosecondTimeOffset();

    // Remote tests
    // void copyFileToSystem();

    void getInvalidUrl();

Q_SIGNALS:
    void exitLoop();

protected Q_SLOTS:
    void slotEntries(KIO::Job *, const KIO::UDSEntryList &lst);
    void slotGetResult(KJob *);
    void slotDataReq(KIO::Job *, QByteArray &);
    void slotResult(KJob *);
    void slotMimetype(KIO::Job *, const QString &);

private:
    void enterLoop();
    enum {
        AlreadyExists = 1
    };
    void copyLocalFile(const QString &src, const QString &dest);
    bool checkXattrFsSupport(const QString &writeTest);
    bool setXattr(const QString &src);
    QList<QByteArray> readXattr(const QString &src);
    void compareXattr(const QString &src, const QString &dest);
    void copyLocalDirectory(const QString &src, const QString &dest, int flags = 0);
    void moveLocalFile(const QString &src, const QString &dest);
    void moveLocalDirectory(const QString &src, const QString &dest);
    // void copyFileToSystem( bool resolve_local_urls );
    void deleteSymlink(bool using_fast_path);
    void deleteManyDirs(bool using_fast_path);
    void deleteManyFilesTogether(bool using_fast_path);
    void moveDestAlreadyExistsAutoRename(const QString &destDir, bool moveDirs);
    // A folder where each write takes 50 ms, so a test can act on a copy that runs. Empty when it
    // is missing, and slowFolderSkipReason() then says why.
    QString slowFolder() const;
    QString slowFolderSkipReason() const;

    int m_result;
    QByteArray m_data;
    QStringList m_names;
    int m_dataReqCount;
    QString m_mimetype;
    QString m_setXattrCmd;
    QString m_getXattrCmd;
    std::function<QStringList(const QString &, const QString &, const QString &)> m_setXattrFormatArgs;
#ifdef FAULTFS_EXECUTABLE
    FaultFsMount m_slowMount;
    bool m_slowMounted = false;
#endif
};

#endif
