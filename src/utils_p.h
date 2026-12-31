/*
    This file is part of the KDE project.
    SPDX-FileCopyrightText: 2017 Anthony Fieroni <bvbfan@abv.bg>
    SPDX-FileCopyrightText: 2022 Ahmad Samir <a.samirh78@gmail.com>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#ifndef KIO_UTILS_P_H
#define KIO_UTILS_P_H

#include <QDir>
#include <QMimeDatabase>
#include <QString>
#include <QUrl>
#include <QtGlobal>
#include <qplatformdefs.h>

#ifdef Q_OS_WIN
// QT_STAT_LNK on Windows MinGW
#include "kioglobal_p.h"
#endif

namespace Utils
{

static const QLatin1Char s_slash('/');

inline bool isAbsoluteLocalPath(const QString &path)
{
    // QDir::isAbsolutePath() will return true if "path" starts with ':', the latter denotes a
    // Qt Resource (qrc).
    // "Local" as in on local disk not in memory (qrc)
    return !path.startsWith(QLatin1Char(':')) && QDir::isAbsolutePath(path);
}

/*
 * Appends a slash to @p path if it's not empty, and doesn't already end with a '/'.
 * This method modifies its arg directly:
 * QString p = "foo";
 * appenSlash(p); // Now p is "foo/"
 *
 * For `const QString&` use slashAppended().
 *
 * All the slash-related methods are modeled after:
 * - QString::chop(), which modifies the string it's called on, and returns void
 * - QString::chopped(), which takes a copy, modifies it, and return it
 */
inline void appendSlash(QString &path)
{
    if (path.isEmpty()) {
        Q_ASSERT_X(false, Q_FUNC_INFO, "Not appending '/' to an empty string");
        return;
    }

    const auto slash = QLatin1Char('/');
    if (!path.endsWith(slash)) {
        path += slash;
    }
}

[[nodiscard]] inline QString slashAppended(QString &&path)
{
    appendSlash(path);
    return path;
}

[[nodiscard]] inline QString slashAppended(const QString &s)
{
    QString path{s};
    appendSlash(path);
    return path;
}

inline void removeTrailingSlash(QString &path)
{
    if (path.endsWith(QLatin1Char('/'))) {
        path.chop(1);
    }
}

inline QString trailingSlashRemoved(QString &&path)
{
    removeTrailingSlash(path);
    return path;
}

inline QString trailingSlashRemoved(const QString &s)
{
    QString path = s;
    removeTrailingSlash(path);
    return path;
}

/*!
 * Appends a slash '/' to @p url path, if url.path() isn't empty and doesn't already
 * end with a slash.
 */
inline void appendSlashToPath(QUrl &url)
{
    const auto slash = QLatin1Char('/');
    QString path = url.path();
    if (!path.isEmpty() && !path.endsWith(slash)) {
        appendSlash(path);
        url.setPath(path);
    }
}

// concatPaths()
inline QString concatPaths(const QString &path1, const QString &path2)
{
    Q_ASSERT(!path2.startsWith(QLatin1Char('/')));

    if (path1.isEmpty()) {
        return path2;
    }

    QString ret = slashAppended(path1);
    ret += path2;
    return ret;
}

inline QString concatPaths(QString &&path1, const QString &path2)
{
    Q_ASSERT(!path2.startsWith(s_slash));

    if (path1.isEmpty()) {
        return path2;
    }

    appendSlash(path1);
    path1 += path2;
    return path1;
}

inline QString concatPaths(const QString &path1, QString &&path2)
{
    Q_ASSERT(!path2.startsWith(s_slash));

    if (path1.isEmpty()) {
        return path2;
    }

    path2.prepend(s_slash);
    path2.prepend(path1);
    return path2;
}

inline QString concatPaths(QString &&path1, QString &&path2)
{
    Q_ASSERT(!path2.startsWith(s_slash));

    if (path1.isEmpty()) {
        return path2;
    }

    appendSlash(path1);
    path1 += path2;
    return path1;
}

// mode_t
inline bool isRegFileMask(mode_t mode)
{
    return (mode & QT_STAT_MASK) == QT_STAT_REG;
}

inline bool isDirMask(mode_t mode)
{
    return (mode & QT_STAT_MASK) == QT_STAT_DIR;
}

inline bool isLinkMask(mode_t mode)
{
    return (mode & QT_STAT_MASK) == QT_STAT_LNK;
}

/*
 * Splits the file name extension off @p fileName and returns the rest, the part a batch rename
 * function operates on. The extension goes to @p extension, without its dot.
 *
 * Only a suffix QMimeDatabase knows counts as an extension; a dot on its own never does, so a
 * name such as "Vol.1 Ch.3.1" comes back whole. A directory has no extension at all.
 *
 * Used by KIO::BatchRenameJob and by KIO::RenameFileDialog, so that the preview shows the name
 * the job goes on to create.
 */
inline QString splitFileNameExtension(const QString &fileName, bool isDir, QString *extension)
{
    if (isDir) {
        extension->clear();
        return fileName;
    }

    QMimeDatabase db;
    *extension = db.suffixForFileName(fileName);
    if (extension->isEmpty()) {
        return fileName;
    }
    return fileName.chopped(extension->length() + 1); // +1 for the dot
}

/*
 * Puts @p extension, as returned by splitFileNameExtension(), back on @p baseName, unless it is
 * empty or @p baseName already ends with it.
 */
inline QString appendFileNameExtension(const QString &baseName, const QString &extension)
{
    const QString suffix = QLatin1Char('.') + extension;
    if (extension.isEmpty() || baseName.endsWith(suffix)) {
        return baseName;
    }
    return baseName + suffix;
}

} // namespace

#endif // KIO_UTILS_P_H
