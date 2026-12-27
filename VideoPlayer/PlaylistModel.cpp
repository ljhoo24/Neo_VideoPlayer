#include "PlaylistModel.h"

#include <QDebug>
#include <QApplication>
#include <QFont>
#include <QPalette>
#include <QPainter>
#include <QFutureWatcher>
#include <QImageReader>
#include <QPromise>
#include <QThreadPool>
#include <QStringList>
#include <algorithm>
#include <cmath>
#include <memory>
#include <ranges>

namespace
{
// Grid thumbnail size — matches MainWindow's QListView iconSize so the
// pixmap is rendered 1:1 without further scaling by the view.
constexpr int kThumbW = 160;
constexpr int kThumbH = 90;
constexpr int kMaxDecodes = 2;
constexpr int kMaxQueuedPaths = 128;

QImage readThumbnail(const QString& path)
{
    QImageReader reader(path);
    const QSize bounds(kThumbW, kThumbH);
    const QSize size = reader.size();
    if (size.isValid())
        reader.setScaledSize(size.scaled(bounds, Qt::KeepAspectRatio));
    const QImage image = reader.read();
    if (image.isNull() || (image.width() <= kThumbW && image.height() <= kThumbH))
        return image;
    return image.scaled(bounds, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}
}

// ============================================================
// Constructor
// ============================================================

PlaylistModel::PlaylistModel(QObject* parent)
    : QAbstractListModel(parent)
{
}

// ============================================================
// QAbstractListModel interface
// ============================================================

int PlaylistModel::rowCount(const QModelIndex& parent) const
{
    if (parent.isValid())
        return 0;

    return static_cast<int>(m_filteredItems.size());
}

QVariant PlaylistModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() >= rowCount())
        return {};

    const MediaItem& item = m_filteredItems[static_cast<std::size_t>(index.row())];

    switch (role)
    {
    case Qt::DisplayRole:
    {
        QStringList details;
        if (item.rating > 0)
            details.append(QString("★ %1").arg(item.rating));
        if (item.id == m_playingId && m_playbackPercent >= 0)
            details.append(QString("%1%").arg(m_playbackPercent));

        QString label = item.title;
        if (!details.isEmpty())
            label += QStringLiteral("  ·  ") + details.join(QStringLiteral("  ·  "));
        if (item.id == m_playingId)
            label.prepend(QStringLiteral("▶  "));
        return label;
    }

    case Qt::FontRole:
        if (item.id == m_playingId)
        {
            QFont font;
            font.setBold(true);
            return font;
        }
        return {};

    case Qt::DecorationRole:
        // Like a mutable cache, scheduling a lazy read leaves model data
        // unchanged. A later GUI-thread callback announces the result.
        return const_cast<PlaylistModel*>(this)->thumbnailFor(index, item.thumbnailPath);

    case Qt::ToolTipRole:
        return item.people.isEmpty() ? item.filePath
            : item.filePath + "\n인물 · " + item.people.join(", ");

    case static_cast<int>(MediaRole::Id):
        return item.id;

    case static_cast<int>(MediaRole::Title):
        return item.title;

    case static_cast<int>(MediaRole::FilePath):
        return item.filePath;

    case static_cast<int>(MediaRole::ThumbnailPath):
        return item.thumbnailPath;

    case static_cast<int>(MediaRole::Rating):
        return item.rating;

    case static_cast<int>(MediaRole::Memo):
        return item.memo;

    case static_cast<int>(MediaRole::DateAdded):
        return item.dateAdded;

    case static_cast<int>(MediaRole::IsPlaying):
        return item.id == m_playingId;

    case static_cast<int>(MediaRole::PlaybackProgress):
        return item.id == m_playingId ? m_playbackPercent : -1;

    default:
        return {};
    }
}

QHash<int, QByteArray> PlaylistModel::roleNames() const
{
    QHash<int, QByteArray> roles = QAbstractListModel::roleNames();
    roles[static_cast<int>(MediaRole::Id)]            = "mediaId";
    roles[static_cast<int>(MediaRole::Title)]         = "title";
    roles[static_cast<int>(MediaRole::FilePath)]      = "filePath";
    roles[static_cast<int>(MediaRole::ThumbnailPath)] = "thumbnailPath";
    roles[static_cast<int>(MediaRole::Rating)]        = "rating";
    roles[static_cast<int>(MediaRole::Memo)]          = "memo";
    roles[static_cast<int>(MediaRole::DateAdded)]     = "dateAdded";
    roles[static_cast<int>(MediaRole::IsPlaying)]     = "isPlaying";
    roles[static_cast<int>(MediaRole::PlaybackProgress)] = "playbackProgress";
    return roles;
}

// ============================================================
// Public API
// ============================================================

void PlaylistModel::loadFromDatabase(DatabaseManager& db)
{
    beginResetModel();
    // Thumbnail paths may have changed (re-scan / regenerated sheets), so
    // drop the cache and let it refill lazily on the next paint.
    resetThumbnailCache();
    m_allItems = db.getAllMedia();
    qDebug() << "[Model] loadFromDatabase: received" << m_allItems.size() << "item(s) from DB";
    applyFilter();
    qDebug() << "[Model] loadFromDatabase: filtered size =" << m_filteredItems.size()
             << "| filter query ='" << m_filterQuery << "'";
    endResetModel();
}

void PlaylistModel::setFilter(const QString& query)
{
    if (m_filterQuery == query)
        return;

    m_filterQuery = query;

    beginResetModel();
    applyFilter();
    endResetModel();
}

void PlaylistModel::setPeopleFilter(QStringList people, bool unclassified)
{
    if (unclassified)
        people.clear();
    if (m_peopleFilter == people && m_unclassifiedOnly == unclassified)
        return;
    beginResetModel();
    m_peopleFilter = people;
    m_unclassifiedOnly = unclassified;
    applyFilter();
    endResetModel();
}

void PlaylistModel::setMinRating(int minRating)
{
    const int clamped = qBound(0, minRating, 100);
    if (m_minRating == clamped)
        return;

    m_minRating = clamped;

    beginResetModel();
    applyFilter();
    endResetModel();
}

void PlaylistModel::setResumePosition(int mediaId, double seconds)
{
    // Not a display role. Avoid resetting the selection when saving progress.
    for (auto* items : { &m_allItems, &m_filteredItems })
    {
        auto it = std::ranges::find(*items, mediaId, &MediaItem::id);
        if (it != items->end()) it->resumePos = seconds;
    }
}

void PlaylistModel::setPlaybackState(int mediaId, double progress)
{
    const int normalizedId = mediaId > 0 ? mediaId : 0;
    int percent = -1;
    if (normalizedId > 0 && std::isfinite(progress))
        percent = qBound(0, qRound(progress * 100.0), 100);

    if (m_playingId == normalizedId && m_playbackPercent == percent)
        return;

    const int previous = m_playingId;
    m_playingId = normalizedId;
    m_playbackPercent = percent;
    const auto notify = [this](int id) {
        const int row = id > 0 ? rowForId(id) : -1;
        if (row >= 0)
            emit dataChanged(index(row), index(row),
                             { Qt::DisplayRole, Qt::FontRole,
                               static_cast<int>(MediaRole::IsPlaying),
                               static_cast<int>(MediaRole::PlaybackProgress) });
    };
    if (previous != normalizedId)
        notify(previous);
    notify(normalizedId);
}

void PlaylistModel::clearThumbnailCache()
{
    resetThumbnailCache();
    if (rowCount() > 0)
        emit dataChanged(index(0), index(rowCount() - 1),
                         { Qt::DecorationRole });
}

void PlaylistModel::updateItem(const MediaItem& updated, bool thumbnailChanged)
{
    // Sync into the master list
    auto it = std::ranges::find_if(m_allItems,
        [id = updated.id](const MediaItem& mi) { return mi.id == id; });

    if (it == m_allItems.end())
        return;

    if (thumbnailChanged || it->thumbnailPath != updated.thumbnailPath)
    {
        invalidateThumbnail(it->thumbnailPath);
        invalidateThumbnail(updated.thumbnailPath);
    }
    // Selection/playback snapshots can predate an import. Only a DB
    // reload replaces people, never a metadata or cover update.
    const QStringList people = it->people;
    *it = updated;
    it->people = people;

    const int row = rowForId(updated.id);
    if ((row >= 0) == matchesFilter(*it))
    {
        if (row >= 0)
        {
            m_filteredItems[static_cast<std::size_t>(row)] = *it;
            emit dataChanged(index(row), index(row));
        }
        return;
    }

    // Only crossing the filter boundary changes the row mapping.
    beginResetModel();
    applyFilter();
    endResetModel();
}

std::optional<MediaItem> PlaylistModel::itemAt(int row) const
{
    if (row < 0 || row >= static_cast<int>(m_filteredItems.size()))
        return std::nullopt;

    return m_filteredItems[static_cast<std::size_t>(row)];
}

int PlaylistModel::adjacentRow(int id, bool forward) const
{
    int visible = 0;
    for (const auto& item : m_allItems)
    {
        const bool included = matchesFilter(item);
        if (item.id == id)
        {
            if (!forward)
                return visible - 1;
            const int next = visible + (included ? 1 : 0);
            return next < rowCount() ? next : -1;
        }
        if (included)
            ++visible;
    }
    return -1;
}

int PlaylistModel::rowForId(int id) const
{
    for (std::size_t i = 0; i < m_filteredItems.size(); ++i)
    {
        if (m_filteredItems[i].id == id)
            return static_cast<int>(i);
    }
    return -1;
}

// ============================================================
// Private helpers
// ============================================================

bool PlaylistModel::matchesFilter(const MediaItem& item) const
{
    return item.rating >= m_minRating &&
           (m_filterQuery.isEmpty() || item.title.contains(m_filterQuery, Qt::CaseInsensitive)) &&
           (!m_unclassifiedOnly || item.people.isEmpty()) &&
           std::ranges::all_of(m_peopleFilter, [&item](const QString& person) {
               return item.people.contains(person);
           });
}

void PlaylistModel::applyFilter()
{
    if (m_filterQuery.isEmpty() && m_minRating == 0 && !hasPeopleFilter())
    {
        m_filteredItems = m_allItems;
        return;
    }

    m_filteredItems.clear();
    for (const auto& item : m_allItems)
    {
        if (matchesFilter(item))
            m_filteredItems.push_back(item);
    }
}

// ============================================================
// Thumbnails (Qt::DecorationRole) — decode only on demand.
// ============================================================

void PlaylistModel::invalidateThumbnail(const QString& path)
{
    if (path.isEmpty())
        return;
    m_thumbCache.remove(path);
    m_thumbRequests.remove(path);
    m_thumbQueue.removeAll(path);
}

void PlaylistModel::resetThumbnailCache()
{
    m_thumbCache.clear();
    m_placeholder = QPixmap();
    m_thumbRequests.clear();
    m_thumbQueue.clear();
    // Running jobs still occupy slots until completion. Their tokens
    // no longer match, so they cannot repopulate the new cache.
}

QPixmap PlaylistModel::thumbnailFor(const QModelIndex& index, const QString& path)
{
    if (path.isEmpty())
        return placeholder();
    if (const auto* cached = m_thumbCache.object(path))
        return *cached;

    const QPersistentModelIndex subscriber(index);
    auto request = m_thumbRequests.find(path);
    if (request != m_thumbRequests.end())
    {
        if (!request->rows.contains(subscriber))
            request->rows.append(subscriber);
        if (m_thumbQueue.removeOne(path))
            m_thumbQueue.append(path);
        return placeholder();
    }

    // Favour newly visible cells when a fast scroll outruns disk reads.
    if (m_thumbQueue.size() >= kMaxQueuedPaths)
        m_thumbRequests.remove(m_thumbQueue.takeFirst());
    m_thumbRequests.insert(path, ThumbnailRequest{++m_nextToken, {subscriber}});
    m_thumbQueue.append(path);
    startThumbnailJobs();
    return placeholder();
}

void PlaylistModel::startThumbnailJobs()
{
    while (m_activeDecodes < kMaxDecodes && !m_thumbQueue.isEmpty())
    {
        const QString path = m_thumbQueue.takeLast();
        const auto queued = m_thumbRequests.constFind(path);
        if (queued == m_thumbRequests.cend())
            continue;
        if (std::ranges::none_of(queued->rows, &QPersistentModelIndex::isValid))
        {
            m_thumbRequests.remove(path); // filtered out before decoding
            continue;
        }
        const quint64 token = queued->token;
        ++m_activeDecodes;

        // The watcher dies with the model. A slow network read can finish
        // independently without touching either the model or a QWidget.
        auto* watcher = new QFutureWatcher<QImage>(this);
        connect(watcher, &QFutureWatcher<QImage>::finished, this,
                [this, watcher, path, token] {
            watcher->deleteLater();
            --m_activeDecodes;
            auto request = m_thumbRequests.find(path);
            if (request != m_thumbRequests.end() && request->token == token)
            {
                const auto rows = request->rows;
                m_thumbRequests.erase(request);
                const QImage image = watcher->result();
                QPixmap pixmap = QPixmap::fromImage(image);
                if (pixmap.isNull())
                    pixmap = placeholder();
                const auto cost = pixmap.width() * pixmap.height() * qMax(4, pixmap.depth() / 8);
                m_thumbCache.insert(path, new QPixmap(pixmap), cost);
                for (const auto& row : rows)
                {
                    const auto role = static_cast<int>(MediaRole::ThumbnailPath);
                    if (row.isValid() && row.data(role).toString() == path)
                        emit dataChanged(row, row, {Qt::DecorationRole});
                }
            }
            startThumbnailJobs();
        });

        auto promise = std::make_shared<QPromise<QImage>>();
        promise->start();
        watcher->setFuture(promise->future());
        QThreadPool::globalInstance()->start([promise, path] {
            promise->addResult(readThumbnail(path));
            promise->finish();
        });
    }
}

QPixmap PlaylistModel::placeholder()
{
    // Fall back to a palette-aware rounded rect with a simple ▶ glyph, so
    // empty/broken thumbnails track both dark and light themes without
    // leaving grid cells blank.
    if (m_placeholder.isNull())
    {
        QPixmap ph(kThumbW, kThumbH);
        ph.fill(Qt::transparent);

        QPainter p(&ph);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF box(0.5, 0.5, kThumbW - 1.0, kThumbH - 1.0);
        const QPalette palette = QApplication::palette();
        p.setBrush(palette.color(QPalette::AlternateBase));
        p.setPen(QPen(palette.color(QPalette::Mid), 1));
        p.drawRoundedRect(box, 6, 6);

        // Centered play triangle.
        p.setPen(Qt::NoPen);
        p.setBrush(palette.color(QPalette::PlaceholderText));
        const double cx = kThumbW / 2.0;
        const double cy = kThumbH / 2.0;
        const QPointF tri[3] = {
            { cx - 9, cy - 11 },
            { cx - 9, cy + 11 },
            { cx + 13, cy      },
        };
        p.drawPolygon(tri, 3);
        p.end();

        m_placeholder = ph;
    }
    return m_placeholder;
}
