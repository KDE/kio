/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2006 David Faure <faure@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/
#ifndef KFILEITEMTEST_H
#define KFILEITEMTEST_H

#include <QObject>

class KFileItemTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void testItemOnUnknownMountIsSlow();
    void initTestCase();
    void testPermissionsString();
    void testRelativeSymlinkGetStatusBarInfo();
    void testNull();
    void testDoesNotExist();
    void testDetach();
    void testMove();
    void testMimeTypeCtor();
    void testBasicFile();
    void testBasicDirectory();
    void testRootDirectory();
    void testHiddenFile();
    void testSuffix_data();
    void testSuffix();
    void testSuffixForDirectoriesAndLinks_data();
    void testSuffixForDirectoriesAndLinks();
    void testSuffixWithUnknownFileType();
    void testSuffixDoesNotDetermineMimeType();
    void testSuffixAfterRename();
    void testMimeTypeOnDemand();
    void testSetDeterminedMimeType();
    void testCmp();
    void testCmpAndInit();
    void testCmpByUrl();
    void testRename();
    void testRefresh();
    void testRefreshWithLocalHostname();
    void testExists();
    void testDotDirectory();
    void testDotDirectoryEmptyIcon();
    void testMimetypeForRemoteFolder();
    void testMimetypeForRemoteFolderWithFileType();
    void testMimetypeForRemoteFileWithUnknownType();
    void testMimetypeForRemoteFileWithAliasType();
    void testDetermineMimeTypeFromSeveralThreads();
    void testCurrentMimetypeForRemoteFolder();
    void testCurrentMimetypeForRemoteFolderWithFileType();
    void testIconNameForCustomFolderIcons();
    void testIconNameForStandardPath();

#ifndef Q_OS_WIN
    void testIsReadable_data();
    void testIsReadable();
    void testIsWritable_data();
    void testIsWritable();
    void testIsExecutable_data();
    void testIsExecutable();
#endif

    void testDecodeFileName_data();
    void testDecodeFileName();
    void testTextOfANameWithASlash();
    void testEncodeFileName_data();
    void testEncodeFileName();

    void testSquareBracketsInFileName();

    // KFileItemListProperties tests
    void testListProperties_data();
    void testListProperties();
#ifndef Q_OS_WIN
    void testNonWritableDirectory();
#endif

    // KIO global tests
    void testIconNameForUrl_data();
    void testIconNameForUrl();
};

#endif
