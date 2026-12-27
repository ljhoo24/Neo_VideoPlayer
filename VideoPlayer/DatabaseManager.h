#pragma once

#include <QList>
#include "LibraryLinks.h"
#include <QString>
#include <QStringList>
#include <QSqlDatabase>
#include <vector>
#include <optional>
#include <cstdint>

// ============================================================
// MediaItem — plain data struct representing one playlist entry
// ============================================================
struct MediaItem
{
    int     id{0};
    QString title;
    QString filePath;
    QString thumbnailPath;
    int     rating{0};
    QString memo;
    QString dateAdded;
    double  resumePos{0.0};   // last playback position in seconds ("이어보기")
    bool    isIndexSheet{false};  // True when the sheet is also the visible cover.
    QStringList people;
    qint64 playCount{0};
    QString sheetPath;            // Independent of the visible cover.
};

struct PeopleChange
{
    int id;
    QString filePath;
    QStringList people;
};

// ============================================================
// Bookmark — a saved timestamp (with an optional note) within one
// media file. Many bookmarks belong to one media row (media_id).
// ============================================================
struct Bookmark
{
    int     id{0};
    int     mediaId{0};
    double  position{0.0};   // playback position in seconds
    QString note;            // optional free-text note (may be empty)
    QString created;         // datetime('now','localtime') string
};

struct MediaCandidate
{
    QString filePath;
    QString thumbnailPath;
    qint64 fileSize{-1};
};

// Keep one ordering group across the short transactions of a single import.
// Counts include only fully committed batches.
struct ImportState
{
    qint64 group{0};
    qint64 added{0};
    qint64 existing{0};
    qint64 paired{0};
    QString firstPath;
};

// ============================================================
// DatabaseManager
//   Wraps all SQLite operations via Qt's QSQLITE driver.
//   Each instance owns an independent DB connection.
// ============================================================
class DatabaseManager
{
public:
    DatabaseManager();
    ~DatabaseManager();

    // Non-copyable, movable
    DatabaseManager(const DatabaseManager&)            = delete;
    DatabaseManager& operator=(const DatabaseManager&) = delete;
    DatabaseManager(DatabaseManager&&)                 = default;
    DatabaseManager& operator=(DatabaseManager&&)      = default;

    [[nodiscard]] bool initialize(const QString& dbPath);
    [[nodiscard]] bool isInitialized() const noexcept { return m_initialized; }
    [[nodiscard]] QString databasePath() const { return m_db.databaseName(); }

    // ---- Write operations ----
    [[nodiscard]] bool importBatch(const std::vector<MediaCandidate>& entries,
                                   bool promoteExisting, ImportState& state);
    [[nodiscard]] bool addMediaFile(const QString& filePath,
                                    const QString& thumbnailPath = QLatin1String(""));
    [[nodiscard]] bool updateRating(int id, int rating);
    [[nodiscard]] bool updateMemo(int id, const QString& memo);
    [[nodiscard]] bool updateMetadata(int id, int rating, const QString& memo);
    [[nodiscard]] QList<LibraryLinks::Row> fileLinks() const;
    [[nodiscard]] bool applyFileLinks(const QList<LibraryLinks::Change>& changes);
    [[nodiscard]] bool setResumePos(int id, double seconds);
    [[nodiscard]] bool incrementPlayCount(int id);
    [[nodiscard]] bool updatePeople(const QList<PeopleChange>& changes);
    [[nodiscard]] bool updateThumbnail(int id, const QString& thumbnailPath,
                                       bool isIndexSheet = false);
    [[nodiscard]] bool updateSheet(int id, const QString& path);
    [[nodiscard]] bool removeMediaFile(int id);
    [[nodiscard]] bool removeMediaFiles(const QList<int>& ids);
    // A single, connection-local undo buffer. No persistent schema changes.
    [[nodiscard]] bool undoRemoval();
    void discardRemoval();
    // Atomically clear every playlist entry and bookmark; never touch files.
    [[nodiscard]] bool clearPlaylist();

    // ---- Bookmarks (per-video timestamp markers) ----
    // addBookmark returns the new row id, or -1 on failure.
    [[nodiscard]] int  addBookmark(int mediaId, double position,
                                   const QString& note);
    [[nodiscard]] bool updateBookmarkNote(int id, const QString& note);
    [[nodiscard]] bool removeBookmark(int id);

    // Sort ahead of other groups without changing the original date added.
    [[nodiscard]] bool bumpToFront(int id);

    // addMediaFile + bumpToFront in one step: registers the file if it is
    // new and moves it to the front of the playlist either way. Returns
    // false only on a database error. *inserted (optional) reports whether
    // a new row was created (true) or an existing one was re-surfaced.
    [[nodiscard]] bool addMediaFileToFront(const QString& filePath,
                                           const QString& thumbnailPath = QLatin1String(""),
                                           bool* inserted = nullptr);

    // ---- Read operations ----
    [[nodiscard]] std::vector<MediaItem> getAllMedia()                          const;
    [[nodiscard]] std::vector<MediaItem> searchMedia(const QString& query)     const;
    [[nodiscard]] std::optional<MediaItem> getMediaById(int id)                const;
    [[nodiscard]] std::optional<MediaItem> getMediaByPath(const QString& path) const;

    // Bookmarks for one media row, ORDER BY position ASC.
    [[nodiscard]] std::vector<Bookmark> getBookmarks(int mediaId) const;

private:
    bool deleteEntries(const QList<int>& ids, bool all);
    QSqlDatabase m_db;
    QString      m_connectionName;
    bool         m_initialized{false};

    [[nodiscard]] bool      createTables();
    // Idempotent schema upgrade for DBs created before a column existed.
    // Runs on every launch right after createTables(); a no-op once applied.
    [[nodiscard]] bool      migrateSchema();
    [[nodiscard]] MediaItem rowToItem(const class QSqlQuery& q) const;
};
