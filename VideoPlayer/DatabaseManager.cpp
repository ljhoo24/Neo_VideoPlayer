#include "DatabaseManager.h"

#include <QSqlQuery>
#include <QSqlError>
#include <QJsonArray>
#include <QJsonDocument>
#include <QFileInfo>
#include <QUuid>
#include <QDebug>
#include <QStringList>
#include <utility>

namespace
{
bool isAdjacentSheet(const QString& video, const QString& candidate)
{
    const QFileInfo file(video), image(candidate);
    const QString base = image.completeBaseName();
    return !candidate.isEmpty() && image.path() == file.path()
        && (base == file.completeBaseName() + "_index" || base == file.fileName() + "_index");
}
}

// ============================================================
// Constructor / Destructor
// ============================================================

DatabaseManager::DatabaseManager()
    : m_connectionName(QUuid::createUuid().toString(QUuid::WithoutBraces))
{
}

DatabaseManager::~DatabaseManager()
{
    if (m_db.isOpen())
        m_db.close();

    // Qt requires the QSqlDatabase handle to be invalidated (no references left)
    // before removeDatabase() is called, otherwise it emits a resource-leak warning.
    m_db = QSqlDatabase();

    QSqlDatabase::removeDatabase(m_connectionName);
}

// ============================================================
// Initialization
// ============================================================

bool DatabaseManager::initialize(const QString& dbPath)
{
    m_db = QSqlDatabase::addDatabase("QSQLITE", m_connectionName);
    m_db.setDatabaseName(dbPath);

    if (!m_db.open())
    {
        qWarning() << "[DB] Failed to open:" << m_db.lastError().text();
        return false;
    }

    // Enable WAL mode for better concurrent performance and enforce
    // bookmark ownership at the SQLite connection level.
    QSqlQuery pragmaQuery(m_db);
    if (!pragmaQuery.exec("PRAGMA journal_mode=WAL"))
        qWarning() << "[DB] enabling WAL failed:"
                   << pragmaQuery.lastError().text();
    if (!pragmaQuery.exec("PRAGMA foreign_keys=ON"))
        qWarning() << "[DB] enabling foreign keys failed:"
                   << pragmaQuery.lastError().text();

    m_initialized = createTables() && migrateSchema();
    return m_initialized;
}

bool DatabaseManager::createTables()
{
    QSqlQuery q(m_db);

    const bool ok = q.exec(R"SQL(
        CREATE TABLE IF NOT EXISTS media_files (
            id             INTEGER PRIMARY KEY AUTOINCREMENT,
            title          TEXT    NOT NULL,
            file_path      TEXT    UNIQUE NOT NULL,
            thumbnail_path TEXT    NOT NULL DEFAULT '',
            rating         INTEGER NOT NULL DEFAULT 0
                               CHECK(rating >= 0 AND rating <= 100),
            memo           TEXT    NOT NULL DEFAULT '',
            date_added     TEXT    NOT NULL
                               DEFAULT (datetime('now', 'localtime')),
            resume_pos     REAL    NOT NULL DEFAULT 0,
            is_index_sheet INTEGER,
            sheet_path     TEXT NOT NULL DEFAULT '',
            sort_group     INTEGER NOT NULL DEFAULT 0,
            sort_position  INTEGER NOT NULL DEFAULT 0
        )
    )SQL");

    if (!ok)
    {
        qWarning() << "[DB] createTables failed:" << q.lastError().text();
        return ok;
    }

    // ---- Bookmarks (per-video timestamp markers) ----
    // Brand-new table, so CREATE TABLE IF NOT EXISTS needs no migration.
    const bool bmOk = q.exec(R"SQL(
        CREATE TABLE IF NOT EXISTS bookmarks (
            id        INTEGER PRIMARY KEY AUTOINCREMENT,
            media_id  INTEGER NOT NULL,
            position  REAL    NOT NULL,
            note      TEXT    NOT NULL DEFAULT '',
            created   TEXT    NOT NULL DEFAULT (datetime('now','localtime')),
            FOREIGN KEY (media_id) REFERENCES media_files(id)
                ON DELETE CASCADE
        )
    )SQL");

    if (!bmOk)
    {
        qWarning() << "[DB] createTables (bookmarks) failed:"
                   << q.lastError().text();
        return bmOk;
    }

    // Lookups are always "all bookmarks for one media row" — index media_id.
    if (!q.exec("CREATE INDEX IF NOT EXISTS idx_bookmarks_media "
                "ON bookmarks(media_id)"))
    {
        qWarning() << "[DB] create bookmark index failed:"
                   << q.lastError().text();
        return false;
    }

    return true;
}

bool DatabaseManager::migrateSchema()
{
    QSqlQuery info(m_db);
    if (!info.exec("PRAGMA table_info(media_files)"))
    {
        qWarning() << "[DB] table_info failed:" << info.lastError().text();
        return false;
    }

    QStringList columns;
    while (info.next())
        columns.append(info.value(1).toString());
    if (info.lastError().isValid())
        return false;
    info.finish();

    // Existing rows retain their order within group zero. Unknown thumbnail
    // provenance stays NULL until a new thumbnail is explicitly saved.
    const auto ensureColumn = [&](const QString& name, const QString& type) {
        if (columns.contains(name, Qt::CaseInsensitive))
            return true;
        QSqlQuery alter(m_db);
        if (alter.exec("ALTER TABLE media_files ADD COLUMN " + name + " " + type))
            return true;
        qWarning() << "[DB] migration failed:" << name << alter.lastError().text();
        return false;
    };
    // Stored on the media row so relinks and deletion undo retain both.
    if (!ensureColumn("people_json", "TEXT NOT NULL DEFAULT '[]'")
        || !ensureColumn("play_count", "INTEGER NOT NULL DEFAULT 0")
        || !ensureColumn("resume_pos", "REAL NOT NULL DEFAULT 0")
        || !ensureColumn("file_size", "INTEGER")
        || !ensureColumn("file_sha256", "TEXT")
        || !ensureColumn("previous_path", "TEXT")
        || !ensureColumn("is_index_sheet", "INTEGER")
        || !ensureColumn("sheet_path", "TEXT NOT NULL DEFAULT ''")
        || !ensureColumn("sort_group", "INTEGER NOT NULL DEFAULT 0")
        || !ensureColumn("sort_position", "INTEGER NOT NULL DEFAULT 0"))
        return false;

    QSqlQuery index(m_db);
    if (!index.exec("CREATE INDEX IF NOT EXISTS idx_media_order ON media_files "
                    "(sort_group DESC, sort_position ASC, date_added DESC, id ASC)"))
    {
        qWarning() << "[DB] order index failed:" << index.lastError().text();
        return false;
    }
    return true;
}

// ============================================================
// Write operations
// ============================================================

bool DatabaseManager::importBatch(const std::vector<MediaCandidate>& entries,
                                  bool promoteExisting, ImportState& state)
{
    if (!m_initialized || entries.empty())
        return false;

    // Acquire the writer lock before choosing a group. The GUI connection
    // can independently move a file to the front between two batches.
    QSqlQuery begin(m_db);
    if (!begin.exec("BEGIN IMMEDIATE"))
    {
        qWarning() << "[DB] cannot start import:" << begin.lastError().text();
        return false;
    }
    const auto rollback = [&](const QSqlQuery& query) {
        qWarning() << "[DB] import rolled back:" << query.lastError().text();
        m_db.rollback();
        return false;
    };

    ImportState next = state;
    if (next.group == 0)
    {
        QSqlQuery group(m_db);
        if (!group.exec("SELECT COALESCE(MAX(sort_group), 0) + 1 FROM media_files")
            || !group.next())
            return rollback(group);
        next.group = group.value(0).toLongLong();
    }

    // Only a path conflict is a duplicate. All other SQL errors must
    // abort the batch instead of being silently ignored.
    QSqlQuery insert(m_db);
    if (!insert.prepare(R"SQL(
            INSERT INTO media_files
                (title, file_path, thumbnail_path, sort_group, sort_position, sheet_path, file_size)
            VALUES (?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(file_path) DO NOTHING
        )SQL"))
        return rollback(insert);

    QSqlQuery promote(m_db);
    QSqlQuery attach(m_db);
    if (!attach.prepare("UPDATE media_files SET sheet_path = :sheet, "
                        "is_index_sheet = CASE WHEN thumbnail_path = '' THEN 1 ELSE is_index_sheet END, "
                        "thumbnail_path = CASE WHEN thumbnail_path = '' THEN :sheet ELSE thumbnail_path END "
                        "WHERE file_path = :file AND sheet_path = '' AND COALESCE(is_index_sheet,0) = 0"))
        return rollback(attach);
    if (promoteExisting
        && !promote.prepare("UPDATE media_files SET sort_group = ?, sort_position = ? "
                            "WHERE file_path = ?"))
        return rollback(promote);

    for (const auto& entry : entries)
    {
        const qint64 position = next.added + next.existing;
        insert.bindValue(0, QFileInfo(entry.filePath).completeBaseName());
        insert.bindValue(1, entry.filePath);
        insert.bindValue(2, entry.thumbnailPath.isNull() ? QStringLiteral("")
                                                       : entry.thumbnailPath);
        insert.bindValue(3, next.group);
        insert.bindValue(4, position);
        const bool paired = isAdjacentSheet(entry.filePath, entry.thumbnailPath);
        insert.bindValue(5, paired ? entry.thumbnailPath : QStringLiteral(""));
        insert.bindValue(6, entry.fileSize >= 0 ? QVariant(entry.fileSize) : QVariant());
        if (!insert.exec())
            return rollback(insert);

        if (insert.numRowsAffected() == 1)
        {
            ++next.added;
            if (!entry.thumbnailPath.isEmpty())
                ++next.paired;
        }
        else
        {
            if (paired)
            {
                attach.bindValue(":file", entry.filePath);
                attach.bindValue(":sheet", entry.thumbnailPath);
                if (!attach.exec())
                    return rollback(attach);
            }
            if (promoteExisting)
            {
                promote.bindValue(0, next.group);
                promote.bindValue(1, position);
                promote.bindValue(2, entry.filePath);
                if (!promote.exec() || promote.numRowsAffected() != 1)
                    return rollback(promote);
            }
            ++next.existing;
        }
        if (next.firstPath.isEmpty())
            next.firstPath = entry.filePath;
    }

    if (!m_db.commit())
    {
        qWarning() << "[DB] import commit failed:" << m_db.lastError().text();
        m_db.rollback();
        return false;
    }
    // If the batch only skipped duplicates it has not reserved a group.
    if (!promoteExisting && next.added == 0)
        next.group = 0;
    state = std::move(next);
    return true;
}

bool DatabaseManager::addMediaFile(const QString& filePath,
                                   const QString& thumbnailPath)
{
    ImportState state;
    return importBatch({{filePath, thumbnailPath}}, false, state) && state.added == 1;
}

bool DatabaseManager::updateRating(int id, int rating)
{
    if (!m_initialized)
        return false;

    QSqlQuery q(m_db);
    q.prepare("UPDATE media_files SET rating = :rating WHERE id = :id");
    q.bindValue(":rating", rating);
    q.bindValue(":id",     id);

    if (!q.exec())
    {
        qWarning() << "[DB] updateRating failed:" << q.lastError().text();
        return false;
    }
    return true;
}

bool DatabaseManager::updateMemo(int id, const QString& memo)
{
    if (!m_initialized)
        return false;

    QSqlQuery q(m_db);
    q.prepare("UPDATE media_files SET memo = :memo WHERE id = :id");
    q.bindValue(":memo", memo);
    q.bindValue(":id",   id);

    if (!q.exec())
    {
        qWarning() << "[DB] updateMemo failed:" << q.lastError().text();
        return false;
    }
    return true;
}

bool DatabaseManager::updateMetadata(int id, int rating, const QString& memo)
{
    if (!m_initialized)
        return false;

    QSqlQuery q(m_db);
    q.prepare("UPDATE media_files SET rating = :rating, memo = :memo "
              "WHERE id = :id");
    q.bindValue(":rating", rating);
    q.bindValue(":memo", memo);
    q.bindValue(":id", id);

    if (!q.exec() || q.numRowsAffected() == 0)
    {
        qWarning() << "[DB] updateMetadata failed:" << q.lastError().text()
                   << "id=" << id;
        return false;
    }
    return true;
}

bool DatabaseManager::incrementPlayCount(int id)
{
    if (!m_initialized)
        return false;
    QSqlQuery query(m_db);
    query.prepare("UPDATE media_files SET play_count = play_count + 1 WHERE id = ?");
    query.addBindValue(id);
    return query.exec() && query.numRowsAffected() == 1;
}

bool DatabaseManager::updatePeople(const QList<PeopleChange>& changes)
{
    if (!m_initialized || changes.isEmpty() || !m_db.transaction())
        return false;
    QSqlQuery query(m_db);
    if (!query.prepare("UPDATE media_files SET people_json = ? WHERE id = ? AND file_path = ?"))
    {
        m_db.rollback();
        return false;
    }
    for (const auto& change : changes)
    {
        const QJsonDocument data(QJsonArray::fromStringList(change.people));
        query.bindValue(0, QString::fromUtf8(data.toJson(QJsonDocument::Compact)));
        query.bindValue(1, change.id);
        query.bindValue(2, change.filePath);
        if (!query.exec() || query.numRowsAffected() != 1)
        {
            m_db.rollback();
            return false;
        }
    }
    if (m_db.commit())
        return true;
    m_db.rollback();
    return false;
}

bool DatabaseManager::setResumePos(int id, double seconds)
{
    if (!m_initialized)
        return false;

    QSqlQuery q(m_db);
    q.prepare("UPDATE media_files SET resume_pos = :p WHERE id = :id");
    q.bindValue(":p",  seconds);
    q.bindValue(":id", id);

    if (!q.exec())
    {
        qWarning() << "[DB] setResumePos failed:" << q.lastError().text();
        return false;
    }
    return true;
}

bool DatabaseManager::updateThumbnail(int id, const QString& thumbnailPath,
                                      bool isIndexSheet)
{
    const auto old = getMediaById(id);
    if (!old)
        return false;

    // Materialize the inferred path of a legacy sheet before replacing its cover.
    QSqlQuery q(m_db);
    q.prepare("UPDATE media_files SET thumbnail_path = :thumb, "
              "is_index_sheet = :sheet, sheet_path = :path WHERE id = :id");
    const auto path = isIndexSheet ? thumbnailPath : old->sheetPath;
    q.bindValue(":path", path.isNull() ? QStringLiteral("") : path);
    q.bindValue(":sheet", isIndexSheet ? 1 : 0);
    q.bindValue(":thumb", thumbnailPath.isNull() ? QStringLiteral("") : thumbnailPath);
    q.bindValue(":id",    id);

    if (!q.exec() || q.numRowsAffected() == 0)
    {
        qWarning() << "[DB] updateThumbnail failed:" << q.lastError().text();
        return false;
    }
    return true;
}

bool DatabaseManager::updateSheet(int id, const QString& path)
{
    const auto old = getMediaById(id);
    if (!old || path.isEmpty())
        return false;
    if (old->thumbnailPath.isEmpty() || old->isIndexSheet)
        return updateThumbnail(id, path, true);
    QSqlQuery q(m_db);
    q.prepare("UPDATE media_files SET sheet_path = ? WHERE id = ?");
    q.addBindValue(path);
    q.addBindValue(id);
    return q.exec() && q.numRowsAffected() == 1;
}

bool DatabaseManager::bumpToFront(int id)
{
    if (!m_initialized)
        return false;

    QSqlQuery q(m_db);
    q.prepare("UPDATE media_files SET sort_group = "
              "(SELECT COALESCE(MAX(sort_group), 0) + 1 FROM media_files), "
              "sort_position = 0 WHERE id = :id");
    q.bindValue(":id", id);
    if (!q.exec() || q.numRowsAffected() != 1)
    {
        qWarning() << "[DB] bumpToFront failed:" << q.lastError().text();
        return false;
    }
    return true;
}

bool DatabaseManager::addMediaFileToFront(const QString& filePath,
                                          const QString& thumbnailPath,
                                          bool* inserted)
{
    ImportState state;
    const bool ok = importBatch({{filePath, thumbnailPath}}, true, state);
    if (inserted)
        *inserted = state.added == 1;
    return ok;
}

bool DatabaseManager::removeMediaFile(int id)
{
    return removeMediaFiles({id});
}

bool DatabaseManager::removeMediaFiles(const QList<int>& ids)
{
    return !ids.isEmpty() && deleteEntries(ids, false);
}

bool DatabaseManager::clearPlaylist()
{
    return deleteEntries({}, true);
}

bool DatabaseManager::deleteEntries(const QList<int>& ids, bool all)
{
    if (!m_initialized || !m_db.transaction())
        return false;

    // Temp tables keep the exact physical column order (including migrated
    // columns and NULL sheet flags). Rollback also retains the previous undo.
    QSqlQuery q(m_db);
    const auto fail = [&] {
        qWarning() << "[DB] removal failed" << q.lastError() << m_db.lastError();
        m_db.rollback();
        return false;
    };
    if (!q.exec("DROP TABLE IF EXISTS temp.removed_media")
        || !q.exec("DROP TABLE IF EXISTS temp.removed_marks")
        || !q.exec("CREATE TEMP TABLE IF NOT EXISTS removal_ids (id INTEGER PRIMARY KEY)")
        || !q.exec("DELETE FROM temp.removal_ids"))
        return fail();

    if (!all)
    {
        if (!q.prepare("INSERT INTO temp.removal_ids VALUES (?)"))
            return fail();
        for (int id : ids)
        {
            q.bindValue(0, id);
            if (!q.exec())
                return fail();
        }
    }

    const QString filter = all ? QString{} :
        QStringLiteral(" WHERE id IN (SELECT id FROM temp.removal_ids)");
    if (!q.exec("CREATE TEMP TABLE removed_media AS SELECT * FROM media_files" + filter)
        || !q.exec("CREATE TEMP TABLE removed_marks AS SELECT * FROM bookmarks "
                   "WHERE media_id IN (SELECT id FROM temp.removed_media)")
        || !q.exec(all ? "DELETE FROM bookmarks" :
                         "DELETE FROM bookmarks WHERE media_id IN (SELECT id FROM temp.removed_media)")
        || !q.exec("DELETE FROM media_files" + filter)
        || (!all && q.numRowsAffected() != ids.size())
        || !q.exec("DELETE FROM temp.removal_ids")
        || !m_db.commit())
        return fail();
    return true;
}

bool DatabaseManager::undoRemoval()
{
    if (!m_initialized || !m_db.transaction())
        return false;
    // Never replace a newly imported file or overwrite newer user edits.
    QSqlQuery q(m_db);
    if (!q.exec("INSERT INTO media_files SELECT * FROM temp.removed_media")
        || !q.exec("INSERT INTO bookmarks SELECT * FROM temp.removed_marks")
        || !q.exec("DROP TABLE temp.removed_marks")
        || !q.exec("DROP TABLE temp.removed_media") || !m_db.commit())
    {
        qWarning() << "[DB] undo failed" << q.lastError() << m_db.lastError();
        m_db.rollback();
        return false;
    }
    return true;
}

void DatabaseManager::discardRemoval()
{
    if (!m_initialized)
        return;
    QSqlQuery q(m_db);
    q.exec("DROP TABLE IF EXISTS temp.removed_marks");
    q.exec("DROP TABLE IF EXISTS temp.removed_media");
}

// ============================================================
// Bookmarks
// ============================================================

int DatabaseManager::addBookmark(int mediaId, double position,
                                 const QString& note)
{
    if (!m_initialized)
        return -1;

    QSqlQuery q(m_db);
    q.prepare(R"SQL(
        INSERT INTO bookmarks (media_id, position, note)
        VALUES (:media, :pos, :note)
    )SQL");
    q.bindValue(":media", mediaId);
    q.bindValue(":pos",   position);
    // Avoid binding SQL NULL into a NOT NULL column on a null QString.
    q.bindValue(":note",  note.isNull() ? QStringLiteral("") : note);

    if (!q.exec())
    {
        qWarning() << "[DB] addBookmark failed:" << q.lastError().text();
        return -1;
    }
    return q.lastInsertId().toInt();
}

bool DatabaseManager::updateBookmarkNote(int id, const QString& note)
{
    if (!m_initialized)
        return false;

    QSqlQuery q(m_db);
    q.prepare("UPDATE bookmarks SET note = :note WHERE id = :id");
    q.bindValue(":note", note.isNull() ? QStringLiteral("") : note);
    q.bindValue(":id",   id);

    if (!q.exec())
    {
        qWarning() << "[DB] updateBookmarkNote failed:" << q.lastError().text();
        return false;
    }
    return true;
}

bool DatabaseManager::removeBookmark(int id)
{
    if (!m_initialized)
        return false;

    QSqlQuery q(m_db);
    q.prepare("DELETE FROM bookmarks WHERE id = :id");
    q.bindValue(":id", id);

    if (!q.exec())
    {
        qWarning() << "[DB] removeBookmark failed:" << q.lastError().text();
        return false;
    }
    return true;
}

std::vector<Bookmark> DatabaseManager::getBookmarks(int mediaId) const
{
    if (!m_initialized)
        return {};

    QSqlQuery q(m_db);
    q.prepare("SELECT id, media_id, position, note, created "
              "FROM bookmarks WHERE media_id = :id ORDER BY position ASC");
    q.bindValue(":id", mediaId);

    if (!q.exec())
    {
        qWarning() << "[DB] getBookmarks failed:" << q.lastError().text();
        return {};
    }

    std::vector<Bookmark> items;
    while (q.next())
    {
        items.push_back(Bookmark{
            .id       = q.value("id").toInt(),
            .mediaId  = q.value("media_id").toInt(),
            .position = q.value("position").toDouble(),
            .note     = q.value("note").toString(),
            .created  = q.value("created").toString(),
        });
    }
    return items;
}

// ============================================================
// Read operations
// ============================================================

MediaItem DatabaseManager::rowToItem(const QSqlQuery& q) const
{
    const QString thumbnail = q.value("thumbnail_path").toString();
    const QString filePath = q.value("file_path").toString();
    const QVariant sheet = q.value("is_index_sheet");
    // Older covers and sheets both used <id>.jpg. Only infer a sheet
    // for a sibling that follows the automatic _index naming convention.
    const bool isSheet = !thumbnail.isEmpty() && (sheet.isNull()
        ? isAdjacentSheet(filePath, thumbnail)
        : sheet.toBool());
    QStringList people;
    const auto labels = q.value("people_json").toByteArray();
    if (labels != "[]")
        for (const auto& name : QJsonDocument::fromJson(labels).array())
            people.append(name.toString());
    const auto sheetPath = q.value("sheet_path").toString();
    return MediaItem
    {
        .id            = q.value("id").toInt(),
        .title         = q.value("title").toString(),
        .filePath      = filePath,
        .thumbnailPath = thumbnail,
        .rating        = q.value("rating").toInt(),
        .memo          = q.value("memo").toString(),
        .dateAdded     = q.value("date_added").toString(),
        .resumePos     = q.value("resume_pos").toDouble(),
        .isIndexSheet  = isSheet,
        .people        = people,
        .playCount     = q.value("play_count").toLongLong(),
        .sheetPath     = sheetPath.isEmpty() && isSheet ? thumbnail : sheetPath,
    };
}

std::vector<MediaItem> DatabaseManager::getAllMedia() const
{
    if (!m_initialized)
    {
        qWarning() << "[DB] getAllMedia: not initialized";
        return {};
    }

    QSqlQuery q(m_db);
    if (!q.exec("SELECT * FROM media_files "
                "ORDER BY sort_group DESC, sort_position ASC, date_added DESC, id ASC"))
    {
        qWarning() << "[DB] getAllMedia SELECT failed:" << q.lastError().text();
        return {};
    }

    std::vector<MediaItem> items;
    while (q.next())
        items.push_back(rowToItem(q));

    qDebug() << "[DB] getAllMedia returning" << items.size() << "item(s)";
    return items;
}

std::vector<MediaItem> DatabaseManager::searchMedia(const QString& query) const
{
    if (!m_initialized)
        return {};

    QSqlQuery q(m_db);
    q.prepare("SELECT * FROM media_files "
              "WHERE title LIKE :query "
              "ORDER BY sort_group DESC, sort_position ASC, date_added DESC, id ASC");
    q.bindValue(":query", "%" + query + "%");

    if (!q.exec())
    {
        qWarning() << "[DB] searchMedia failed:" << q.lastError().text();
        return {};
    }

    std::vector<MediaItem> items;
    while (q.next())
        items.push_back(rowToItem(q));

    return items;
}

std::optional<MediaItem> DatabaseManager::getMediaById(int id) const
{
    if (!m_initialized)
        return std::nullopt;

    QSqlQuery q(m_db);
    q.prepare("SELECT * FROM media_files WHERE id = :id");
    q.bindValue(":id", id);

    if (!q.exec() || !q.next())
        return std::nullopt;

    return rowToItem(q);
}

std::optional<MediaItem> DatabaseManager::getMediaByPath(const QString& path) const
{
    if (!m_initialized)
        return std::nullopt;

    QSqlQuery q(m_db);
    q.prepare("SELECT * FROM media_files WHERE file_path = :path");
    q.bindValue(":path", path);

    if (!q.exec() || !q.next())
        return std::nullopt;

    return rowToItem(q);
}
