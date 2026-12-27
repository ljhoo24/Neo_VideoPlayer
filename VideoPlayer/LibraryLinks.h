#pragma once

#include <QDateTime>
#include <QList>
#include <QPromise>
#include <QStringList>

namespace LibraryLinks {
enum class Mode { History, Folder, Manual, Previous, Audit };

// Filesystem probes use value snapshots. No player state or writable SQL
// connection is passed to a scan worker.
struct Row
{
    int id;
    QString path, thumbnail, sheet, previous;
    qint64 size;
    QString digest;
};

struct Change
{
    Row source;
    QString destination, thumbnail, sheet;
    qint64 size;
    QDateTime modified;
    QString digest, reason;
    bool verified;
};

struct Result
{
    QList<Change> changes;
    QList<QStringList> duplicates;
    QString error;
    int unavailable{0};
    int rejected{0};
};

Result scan(const QList<Row>& rows, Mode mode, const QString& input, int selectedId,
            QPromise<Result>& work);
bool stillCurrent(const QList<Change>& changes, QPromise<bool>& work);
} // namespace LibraryLinks
