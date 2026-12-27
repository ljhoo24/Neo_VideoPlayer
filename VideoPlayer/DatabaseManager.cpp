#include "DatabaseManager.h"

#include <QSqlQuery>
#include <QSqlError>
#include <QFileInfo>
#include <QUuid>
#include <QDebug>
#include <QStringList>
#include <utility>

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
    if (!ensureColumn("resume_pos", "REAL NOT NULL DEFAULT 0")
        || !ensureColumn("is_index_sheet", "INTEGER")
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
                (title, file_path, thumbnail_path, sort_group, sort_position)
            VALUES (?, ?, ?, ?, ?)
            ON CONFLICT(file_path) DO NOTHING
        )SQL"))
        return rollback(insert);

    QSqlQuery promote(m_db);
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
    if (!m_initialized)
        return false;

    QSqlQuery q(m_db);
    q.prepare("UPDATE media_files SET thumbnail_path = :thumb, "
              "is_index_sheet = :sheet WHERE id = :id");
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
    if (!m_initialized)
        return false;

    if (!m_db.transaction())
    {
        qWarning() << "[DB] removeMediaFile: begin transaction failed:"
                   << m_db.lastError().text();
        return false;
    }

    // Explicit deletion also covers databases created before the foreign-key
    // clause was added. Both statements are one transaction, so a failure
    // can never leave an orphaned or half-deleted playlist entry.
    {
        QSqlQuery bm(m_db);
        bm.prepare("DELETE FROM bookmarks WHERE media_id = :id");
        bm.bindValue(":id", id);
        if (!bm.exec())
        {
            qWarning() << "[DB] removeMediaFile: delete bookmarks failed:"
                       << bm.lastError().text();
            m_db.rollback();
            return false;
        }
    }

    QSqlQuery q(m_db);
    q.prepare("DELETE FROM media_files WHERE id = :id");
    q.bindValue(":id", id);

    if (!q.exec() || q.numRowsAffected() == 0)
    {
        qWarning() << "[DB] removeMediaFile failed:" << q.lastError().text();
        m_db.rollback();
        return false;
    }

    if (!m_db.commit())
    {
        qWarning() << "[DB] removeMediaFile: commit failed:"
                   << m_db.lastError().text();
        m_db.rollback();
        return false;
    }
    return true;
}

bool DatabaseManager::clearPlaylist()
{
    if (!m_initialized)
        return false;

    if (!m_db.transaction())
    {
        qWarning() << "[DB] clearPlaylist: begin transaction failed:"
                   << m_db.lastError().text();
        return false;
    }

    // Explicit bookmark cleanup also supports old databases without an
    // ON DELETE CASCADE constraint. Keep both deletes in one transaction.
    QSqlQuery q(m_db);
    if (!q.exec("DELETE FROM bookmarks") || !q.exec("DELETE FROM media_files"))
    {
        qWarning() << "[DB] clearPlaylist failed:" << q.lastError().text();
        m_db.rollback();
        return false;
    }

    if (!m_db.commit())
    {
        qWarning() << "[DB] clearPlaylist: commit failed:"
                   << m_db.lastError().text();
        m_db.rollback();
        return false;
    }
    return true;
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
        ? QFileInfo(thumbnail).path() == QFileInfo(filePath).path()
            && QFileInfo(thumbnail).completeBaseName()
                == QFileInfo(filePath).completeBaseName() + QStringLiteral("_index")
        : sheet.toBool());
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
