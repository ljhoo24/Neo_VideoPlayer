#include "LibraryLinks.h"
#include "DatabaseManager.h"
#include "MediaImportJob.h"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QUuid>
#include <algorithm>
#include <utility>

namespace LibraryLinks {
namespace {

QString clean(const QString& path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(path));
}

QString key(const QString& path)
{
#ifdef Q_OS_WIN
    return clean(path).toCaseFolded();
#else
    return clean(path);
#endif
}

struct Move
{
    QString to, digest;
    bool fileOnly;
};

// One operation may rename the video and then its parent directories. Follow
// the first applicable operation in chronological order, not a global replace.
class History
{
public:
    bool load(const QString& path, QPromise<Result>& work)
    {
        if (!path.endsWith(".jsonl", Qt::CaseInsensitive))
        {
            const QString name = QUuid::createUuid().toString();
            bool ok;
            {
                auto db = QSqlDatabase::addDatabase("QSQLITE", name);
                db.setDatabaseName(path);
                db.setConnectOptions("QSQLITE_OPEN_READONLY");
                ok = db.open() && loadPhotoHistory(db, work);
            }
            QSqlDatabase::removeDatabase(name);
            return ok;
        }

        QFile input(path);
        if (!input.open(QIODevice::ReadOnly))
            return false;
        while (!input.atEnd() && !work.isCanceled())
        {
            const QByteArray line = input.readLine(1024 * 1024);
            if (line.isEmpty() && input.error() != QFile::NoError)
                return false;
            if (line.trimmed().isEmpty())
                continue;
            const auto obj = QJsonDocument::fromJson(line).object();
            const QString kind = obj.value("kind").toString();
            if ((!kind.isEmpty() && kind != "file" && kind != "directory") ||
                !append(obj.value("src").toString(), obj.value("dst").toString(),
                        obj.value("sha256").toString(), kind == "file"))
                return false;
        }
        return input.error() == QFile::NoError;
    }

    QString follow(QString path, QString* digest = nullptr) const
    {
        path = clean(path);
        int next = 0;
        while (next < moves.size())
        {
            int best = static_cast<int>(moves.size());
            QString part = path;
            int matchLength = 0;
            while (!part.isEmpty())
            {
                const auto found = bySource.constFind(key(part));
                if (found != bySource.cend())
                {
                    auto it = std::lower_bound(found->cbegin(), found->cend(), next);
                    while (it != found->cend() && *it < best)
                    {
                        if (part.size() == path.size() || !moves[*it].fileOnly)
                        {
                            best = *it;
                            matchLength = static_cast<int>(part.size());
                            break;
                        }
                        ++it;
                    }
                }
                const auto sep = part.lastIndexOf('/');
                if (sep <= 0)
                    break;
                part.truncate(sep);
            }
            if (best == moves.size())
                break;
            const Move& move = moves[best];
            if (digest && !move.digest.isEmpty())
            {
                if (!digest->isEmpty() && *digest != move.digest)
                    return {};
                *digest = move.digest;
            }
            path = move.to + path.mid(matchLength);
            next = best + 1;
        }
        return path;
    }

private:
    bool append(const QString& src, const QString& dst, const QString& sha, bool file)
    {
        if (src.isEmpty() || dst.isEmpty() || !QDir::isAbsolutePath(src) ||
            !QDir::isAbsolutePath(dst) || src.startsWith(':') || dst.startsWith(':') ||
            src.contains(QChar::Null) || dst.contains(QChar::Null))
            return false;
        bySource[key(src)].append(static_cast<int>(moves.size()));
        moves.append(Move{clean(dst), sha.toLower(), file});
        return true;
    }

    bool loadPhotoHistory(QSqlDatabase& db, QPromise<Result>& work)
    {
        QSqlQuery q(db);
        q.setForwardOnly(true);
        if (!q.exec(R"SQL(
            SELECT e.source, e.destination, e.state, e.sha256
            FROM entries e JOIN jobs j ON e.job_id=j.id
            WHERE j.finished_at IS NOT NULL AND j.state IN ('completed','cancelled','interrupted','undo_partial','undone')
              AND e.state IN ('moved','undone')
            ORDER BY CASE WHEN e.state='undone' THEN j.finished_at ELSE j.created_at END,
                     j.id, CASE WHEN e.state='undone' THEN -e.ordinal ELSE e.ordinal END
        )SQL"))
            return false;
        while (!work.isCanceled() && q.next())
        {
            const bool undo = q.value(2).toString() == "undone";
            const auto digest = q.value(3).toString();
            if (digest.size() != 64 ||
                !append(q.value(undo ? 1 : 0).toString(), q.value(undo ? 0 : 1).toString(),
                        digest, true))
                return false;
        }
        return !q.lastError().isValid();
    }

    QList<Move> moves;
    QHash<QString, QList<int>> bySource;
};

QString fingerprint(const QFileInfo& info, QPromise<Result>& work)
{
    QFile file(info.filePath());
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash sha(QCryptographicHash::Sha256);
    QByteArray buffer(1024 * 1024, Qt::Uninitialized);
    qint64 total = 0;
    while (!file.atEnd())
    {
        if (work.isCanceled())
            return {};
        const auto count = file.read(buffer.data(), buffer.size());
        if (count <= 0)
            return {};
        sha.addData(QByteArrayView(buffer.constData(), count));
        total += count;
    }
    const QFileInfo after(info.filePath());
    if (file.error() != QFile::NoError || total != info.size() ||
        after.size() != info.size() || after.lastModified() != info.lastModified())
        return {};
    return QString::fromLatin1(sha.result().toHex());
}

QString sheetAfterMove(const QString& path, const QString& replacement, const History& history)
{
    if (path.isEmpty())
        return path;
    const QString next = history.follow(path);
    if (!next.isEmpty() && QFileInfo(next).isFile())
        return next;
    return !replacement.isEmpty() ? replacement : path;
}

} // namespace

Result scan(const QList<Row>& rows, Mode mode, const QString& input, int selectedId,
            QPromise<Result>& work)
{
    Result result;
    History history;
    if (mode == Mode::History)
    {
        if (input.endsWith(".undone.jsonl", Qt::CaseInsensitive))
        {
            result.error = "FaceSort의 완료된 되돌림 로그만으로는 이동 여부를 판단할 수 없습니다.\n"
                           "‘이전 경로에서 다시 찾기’를 사용하세요.";
            return result;
        }
        if (!history.load(input, work))
        {
            result.error = "이력을 읽을 수 없습니다. 이동 이력 JSONL 또는 PhotoFileManager의 "
                           "history.sqlite3 파일을 선택하세요.";
            return result;
        }
    }

    QSet<QString> registered;
    for (const auto& row : rows)
        registered.insert(key(row.path));

    QHash<QString, QStringList> duplicateGroups;
    QHash<QString, QList<int>> missingNames;
    QHash<qint64, QList<int>> missingSizes;

    const auto propose = [&](const Row& row, const QFileInfo& target, QString expected,
                             QString reason, QString digest = QString()) {
        const QString dest = clean(target.absoluteFilePath());
        if (!target.isFile() || !target.isReadable() || !MediaImportJob::isVideoFile(dest) ||
            (row.size >= 0 && target.size() != row.size) ||
            (registered.contains(key(dest)) && key(row.path) != key(dest)) ||
            (!expected.isEmpty() && !row.digest.isEmpty() && row.digest != expected))
        {
            ++result.rejected;
            return;
        }
        if (expected.isEmpty())
            expected = row.digest;
        if (digest.isEmpty() && !expected.isEmpty())
            digest = fingerprint(target, work);
        if (!expected.isEmpty() && digest != expected)
        {
            ++result.rejected;
            return;
        }

        const QString replacement = MediaImportJob::findIndexSheetFor(dest);
        const QString sheet = row.sheet.isEmpty() ? replacement :
            sheetAfterMove(row.sheet, replacement, history);
        const bool coverIsSheet = !row.thumbnail.isEmpty() &&
            (row.thumbnail == row.sheet ||
             (QFileInfo(row.thumbnail).path() == QFileInfo(row.path).path() &&
              QFileInfo(row.thumbnail).completeBaseName().endsWith("_index", Qt::CaseInsensitive)));
        const QString thumb = sheetAfterMove(row.thumbnail, coverIsSheet ? replacement : QString{}, history);
        const bool verified = !row.digest.isEmpty() && row.digest == digest;
        if (verified)
            reason += " · 등록 지문 일치";
        else if (!expected.isEmpty())
            reason += " · 이력 지문 일치 · 직접 확인";
        else
            reason += row.size >= 0 ? " · 크기 일치" : " · 직접 확인";
        result.changes.append(Change{row, dest, thumb, sheet, target.size(),
            target.lastModified(), digest, reason, verified});
    };

    work.setProgressRange(0, static_cast<int>(rows.size()) + 1);
    for (int i = 0; i < rows.size() && !work.isCanceled(); ++i)
    {
        const auto& row = rows[i];
        if (mode == Mode::Manual && row.id != selectedId)
            continue;
        const QFileInfo original(row.path);
        work.setProgressValueAndText(i + 1, QString("파일 확인 중 · %1 / %2\n%3")
            .arg(i + 1).arg(rows.size()).arg(original.fileName().left(60)));
        if (mode == Mode::Audit)
        {
            if (!original.isFile() || !original.isReadable())
            {
                ++result.unavailable;
                continue;
            }
            const QString digest = fingerprint(original, work);
            if (digest.isEmpty() || (row.size >= 0 && row.size != original.size()) ||
                (!row.digest.isEmpty() && row.digest != digest))
            {
                ++result.rejected;
                continue;
            }
            result.changes.append(Change{row, row.path, row.thumbnail, row.sheet, original.size(),
                original.lastModified(), digest, {}, true});
            duplicateGroups[QString::number(original.size()) + '/' + digest].append(row.path);
            continue;
        }
        if (mode == Mode::Folder)
        {
            if (!original.exists())
            {
                ++result.unavailable;
                if (row.digest.isEmpty() || row.size < 0)
                    missingNames[key(original.fileName())].append(i);
                else
                    missingSizes[row.size].append(i);
            }
            continue;
        }

        QString expected, destination, reason;
        if (mode == Mode::Manual)
        {
            destination = input;
            reason = "직접 지정";
        }
        else if (mode == Mode::Previous)
        {
            destination = row.previous;
            reason = "이전 경로";
        }
        else
        {
            destination = history.follow(row.path, &expected);
            reason = "이동 이력";
        }
        if (destination.isEmpty() || clean(destination) == clean(row.path))
            continue;
        if (original.exists() && key(destination) != key(row.path))
        {
            ++result.rejected;
            continue;
        }
        propose(row, QFileInfo(destination), expected, reason);
    }
    if (mode == Mode::Audit)
    {
        for (const auto& paths : std::as_const(duplicateGroups))
            if (paths.size() > 1)
                result.duplicates.append(paths);
    }
    if (mode == Mode::Folder && result.unavailable > 0)
    {
        work.setProgressRange(0, 0);
        work.setProgressValueAndText(0, "선택한 폴더에서 누락 영상을 찾고 있습니다…");
        QDirIterator it(input, QDir::Files | QDir::NoSymLinks | QDir::Readable,
                        QDirIterator::Subdirectories);
        while (!work.isCanceled() && it.hasNext())
        {
            const QFileInfo target = it.nextFileInfo();
            if (!MediaImportJob::isVideoFile(target.filePath()) ||
                registered.contains(key(target.absoluteFilePath())))
                continue;
            for (int i : missingNames.value(key(target.fileName())))
                propose(rows[i], target, {}, "파일명");
            const auto matches = missingSizes.constFind(target.size());
            if (matches == missingSizes.cend())
                continue;
            const auto digest = fingerprint(target, work);
            for (int i : *matches)
                if (rows[i].digest == digest)
                    propose(rows[i], target, digest, "폴더 검색", digest);
        }
    }
    return result;
}

bool stillCurrent(const QList<Change>& changes, QPromise<bool>& work)
{
    for (const auto& change : changes)
    {
        if (work.isCanceled())
            return false;
        const QFileInfo info(change.destination);
        if (!info.isFile() || !info.isReadable() || info.size() != change.size ||
            info.lastModified() != change.modified ||
            (key(change.source.path) != key(change.destination) &&
             QFileInfo::exists(change.source.path)))
            return false;
    }
    return true;
}
} // namespace LibraryLinks

QList<LibraryLinks::Row> DatabaseManager::fileLinks() const
{
    QList<LibraryLinks::Row> rows;
    QSqlQuery q(m_db);
    q.setForwardOnly(true);
    const QString sheet = m_db.record("media_files").contains("sheet_path")
        ? QStringLiteral("sheet_path") : QStringLiteral("''");
    if (!q.exec("SELECT id,file_path,thumbnail_path,previous_path,file_size,file_sha256,"
                + sheet + " FROM media_files ORDER BY id"))
        return {};
    while (q.next())
        rows.append(LibraryLinks::Row{q.value(0).toInt(), q.value(1).toString(),
            q.value(2).toString(), q.value(6).toString(), q.value(3).toString(),
            q.value(4).isNull() ? -1 : q.value(4).toLongLong(), q.value(5).toString()});
    if (q.lastError().isValid())
        return {};
    return rows;
}

bool DatabaseManager::applyFileLinks(const QList<LibraryLinks::Change>& changes)
{
    using LibraryLinks::key;
    if (changes.isEmpty() || !m_db.transaction())
        return false;
    const auto fail = [this] { m_db.rollback(); return false; };
    QHash<QString, int> occupied;
    const auto rows = fileLinks();
    if (rows.isEmpty())
        return fail();
    for (const auto& row : rows)
        occupied.insert(key(row.path), row.id);

    const bool hasSheet = m_db.record("media_files").contains("sheet_path");
    QSqlQuery update(m_db);
    QSqlQuery fingerprint(m_db);
    if (!fingerprint.prepare("UPDATE media_files SET file_size=?, file_sha256=?"
                             " WHERE id=? AND file_path=? AND coalesce(file_sha256,'')=?"))
        return fail();
    const QString sheet = hasSheet ? ", sheet_path=:sheet" : "";
    if (!update.prepare(
        "UPDATE media_files SET file_size=:size, file_sha256=:digest, "
        "previous_path=file_path, "
        "file_path=:dest, title=CASE WHEN title=:oldTitle THEN :newTitle ELSE title END, "
        "thumbnail_path=:thumbnail" + sheet +
        " WHERE id=:id AND file_path=:src AND coalesce(file_sha256,'')=:oldDigest"
        " AND thumbnail_path=:oldThumb" +
        (hasSheet ? " AND coalesce(sheet_path,'')=:oldSheet" : "")))
        return fail();
    QSet<int> changed;
    for (const auto& change : changes)
    {
        const auto& row = change.source;
        const auto text = [](const QString& value) { return value.isNull() ? QStringLiteral("") : value; };
        if (row.path == change.destination)
        {
            // Auditing must never overwrite a cover edited during the scan.
            fingerprint.bindValue(0, change.size);
            fingerprint.bindValue(1, change.digest);
            fingerprint.bindValue(2, row.id);
            fingerprint.bindValue(3, row.path);
            fingerprint.bindValue(4, text(row.digest));
            if (!fingerprint.exec() || fingerprint.numRowsAffected() != 1)
                return fail();
            continue;
        }
        const auto dest = key(change.destination);
        if (changed.contains(row.id) || (occupied.contains(dest) && occupied[dest] != row.id))
            return fail();
        changed.insert(row.id);
        occupied.insert(dest, row.id);
        update.bindValue(":size", change.size);
        update.bindValue(":digest", change.digest);
        update.bindValue(":dest", change.destination);
        update.bindValue(":oldTitle", QFileInfo(row.path).completeBaseName());
        update.bindValue(":newTitle", QFileInfo(change.destination).completeBaseName());
        update.bindValue(":thumbnail", text(change.thumbnail));
        update.bindValue(":oldThumb", text(row.thumbnail));
        if (hasSheet)
        {
            update.bindValue(":sheet", text(change.sheet));
            update.bindValue(":oldSheet", text(row.sheet));
        }
        update.bindValue(":id", row.id);
        update.bindValue(":src", row.path);
        update.bindValue(":oldDigest", text(row.digest));
        if (!update.exec() || update.numRowsAffected() != 1)
            return fail();
    }
    if (!m_db.commit())
        return fail();
    return true;
}
