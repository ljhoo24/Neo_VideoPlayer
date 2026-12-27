#pragma once

#include <QAbstractListModel>
#include <QCache>
#include <QHash>
#include <QPixmap>
#include <QStringList>
#include <vector>
#include <optional>
#include "DatabaseManager.h"

// ============================================================
// PlaylistModel
//   Qt model backed by a std::vector<MediaItem>.
//   Supports live text filtering without re-querying the DB.
// ============================================================
class PlaylistModel final : public QAbstractListModel
{
    Q_OBJECT

public:
    // Custom roles beyond Qt::DisplayRole
    enum class MediaRole : int
    {
        Id            = Qt::UserRole + 1,
        FilePath      = Qt::UserRole + 2,
        ThumbnailPath = Qt::UserRole + 3,
        Rating        = Qt::UserRole + 4,
        Memo          = Qt::UserRole + 5,
        DateAdded     = Qt::UserRole + 6,
        IsPlaying     = Qt::UserRole + 7,
        PlaybackProgress = Qt::UserRole + 8,
        Title         = Qt::UserRole + 9,
    };

    explicit PlaylistModel(QObject* parent = nullptr);

    // ---- QAbstractListModel interface ----
    [[nodiscard]] int     rowCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

    // ---- Public API ----
    void loadFromDatabase(DatabaseManager& db);
    void setFilter(const QString& query);
    void setMinRating(int minRating);
    void setPeopleFilter(QStringList people, bool unclassified = false);
    const QStringList& peopleFilter() const { return m_peopleFilter; }
    bool unclassifiedOnly() const { return m_unclassifiedOnly; }
    bool hasPeopleFilter() const { return m_unclassifiedOnly || !m_peopleFilter.isEmpty(); }
    void setResumePosition(int mediaId, double seconds);
    void setPlaybackState(int mediaId, double progress);
    void clearThumbnailCache();
    [[nodiscard]] int minRating() const noexcept { return m_minRating; }
    [[nodiscard]] int totalItemCount() const noexcept
    {
        return static_cast<int>(m_allItems.size());
    }
    // Image replacement can overwrite an unchanged path. Pure metadata edits
    // opt out of eviction to avoid unnecessary decoding.
    void updateItem(const MediaItem& updated, bool thumbnailChanged = true);

    [[nodiscard]] std::optional<MediaItem> itemAt(int row) const;

    // Find the row of the entry with the given media id in the current
    // filtered view. Returns -1 if no match (e.g. the entry was deleted,
    // or it's hidden by the active filter). Used to restore the
    // last-played selection across application restarts.
    [[nodiscard]] int rowForId(int id) const;
    // The anchor can be hidden by a search or a newly saved rating.
    [[nodiscard]] int adjacentRow(int id, bool forward) const;

private:
    std::vector<MediaItem> m_allItems;
    std::vector<MediaItem> m_filteredItems;
    QString                m_filterQuery;
    int                    m_minRating{0};
    QStringList            m_peopleFilter;
    bool                   m_unclassifiedOnly{false};
    int                    m_playingId{0};
    int                    m_playbackPercent{-1};

    // All state, including pixmaps, stays on the GUI thread. Background
    // jobs only take a path and return a QImage.
    struct ThumbnailRequest
    {
        quint64 token{0};
        QList<QPersistentModelIndex> rows;
    };
    QCache<QString, QPixmap> m_thumbCache{32 * 1024 * 1024}; // cost in bytes
    QPixmap m_placeholder;
    QHash<QString, ThumbnailRequest> m_thumbRequests;
    QStringList m_thumbQueue;
    quint64 m_nextToken{0};
    int m_activeDecodes{0};

    [[nodiscard]] QPixmap thumbnailFor(const QModelIndex& index, const QString& path);
    [[nodiscard]] QPixmap placeholder();
    void startThumbnailJobs();
    void invalidateThumbnail(const QString& path);
    void resetThumbnailCache();

    [[nodiscard]] bool matchesFilter(const MediaItem& item) const;
    void applyFilter();
};
