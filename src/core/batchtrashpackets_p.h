/*
    This file is part of the KDE libraries
    SPDX-FileCopyrightText: 2026 Chinmoy Pradhan <chinmoy.pradhan@machinesoul.in>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#ifndef KIO_BATCHTRASHPACKETS_P_H
#define KIO_BATCHTRASHPACKETS_P_H

#include <QDataStream>
#include <QIODevice>
#include <QStringList>
#include <QUrl>

#include <optional>

namespace KIO
{
// The special() sub-command of the trash worker that trashes a list of local files.
constexpr qint32 BatchTrashCommand = 5;

// The most files one batch trash request may name. Trashing more takes several requests.
constexpr int BatchTrashMaxFiles = 512;

inline QByteArray writeBatchTrashRequest(const QStringList &paths)
{
    QByteArray data;
    QDataStream stream(&data, QIODevice::WriteOnly);
    stream << BatchTrashCommand << paths;
    return data;
}

// Reads what follows the sub-command. Empty when the request does not decode, or names too many files.
inline std::optional<QStringList> readBatchTrashRequest(QDataStream &stream)
{
    QStringList paths;
    stream >> paths;
    if (stream.status() != QDataStream::Ok || paths.size() > BatchTrashMaxFiles) {
        return std::nullopt;
    }
    return paths;
}

// Sent on the data channel for each file the worker trashed, in the order of the request.
struct BatchTrashedFile {
    qint32 index = -1; // in the request
    QUrl trashUrl;
};

inline QByteArray writeBatchTrashedFile(const BatchTrashedFile &file)
{
    QByteArray data;
    QDataStream stream(&data, QIODevice::WriteOnly);
    stream << file.index << file.trashUrl;
    return data;
}

inline std::optional<BatchTrashedFile> readBatchTrashedFile(const QByteArray &data)
{
    QDataStream stream(data);
    BatchTrashedFile file;
    stream >> file.index >> file.trashUrl;
    if (stream.status() != QDataStream::Ok) {
        return std::nullopt;
    }
    return file;
}
}

#endif
