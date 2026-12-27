#include "DatabaseManager.h"
#include "PlaylistModel.h"

#include <QColor>
#include <QFile>
#include <QFont>
#include <QImage>
#include <QPixmap>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QUuid>
#include <QtTest>

#include <memory>

class VideoPlayerCoreTests final : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void databaseRejectsDuplicatesAndFindsRows();
    void addingAnExistingFileToFrontReordersIt();
    void droppedBatchesKeepOrderAndExistingMetadata();
    void failedImportRollsBackOnlyTheCurrentBatch();
    void metadataUpdateIsAtomic();
    void bookmarksFollowMediaLifetime();
    void clearingPlaylistRemovesHiddenEntriesButPreservesFiles();
    void clearingPlaylistRollsBackOnFailure();
    void removalUndoRestoresSelectedAndHiddenRows();
    void removalUndoDoesNotOverwriteNewerImports();
    void legacyDatabaseIsMigrated();
    void playlistFilteringAndUpdatesStayConsistent();
    void navigationStillUsesAHiddenPlayingItem();
    void thumbnailKindSurvivesPathReuse();
    void thumbnailCacheRefreshesAnOverwrittenPath();

private:
    QString mediaPath(const QString& fileName) const;
    MediaItem addMedia(const QString& fileName,
                       const QString& thumbnailPath = {});

    std::unique_ptr<QTemporaryDir> m_tempDir;
    std::unique_ptr<DatabaseManager> m_db;
};

void VideoPlayerCoreTests::init()
{
    m_tempDir = std::make_unique<QTemporaryDir>();
    QVERIFY2(m_tempDir->isValid(), "Could not create the test directory");

    m_db = std::make_unique<DatabaseManager>();
    QVERIFY2(m_db->initialize(m_tempDir->filePath("library.sqlite")),
             "Could not initialize the test database");
}

void VideoPlayerCoreTests::cleanup()
{
    // Close SQLite before QTemporaryDir removes its database and WAL files.
    m_db.reset();
    m_tempDir.reset();
}

QString VideoPlayerCoreTests::mediaPath(const QString& fileName) const
{
    return m_tempDir->filePath(fileName);
}

MediaItem VideoPlayerCoreTests::addMedia(const QString& fileName,
                                         const QString& thumbnailPath)
{
    const QString path = mediaPath(fileName);
    if (!m_db->addMediaFile(path, thumbnailPath))
        return {};
    const auto item = m_db->getMediaByPath(path);
    return item.value_or(MediaItem{});
}

void VideoPlayerCoreTests::databaseRejectsDuplicatesAndFindsRows()
{
    const QString path = mediaPath("Alpha.Movie.mp4");
    QVERIFY(m_db->addMediaFile(path));
    QVERIFY(!m_db->addMediaFile(path));

    const auto byPath = m_db->getMediaByPath(path);
    QVERIFY(byPath.has_value());
    QVERIFY(byPath->id > 0);
    QCOMPARE(byPath->title, QString("Alpha.Movie"));

    const auto byId = m_db->getMediaById(byPath->id);
    QVERIFY(byId.has_value());
    QCOMPARE(byId->filePath, path);
    QCOMPARE(m_db->getAllMedia().size(), std::size_t{1});
}

void VideoPlayerCoreTests::addingAnExistingFileToFrontReordersIt()
{
    // Each independent insertion has its own ordering group, even if
    // several date_added timestamps are identical.
    const MediaItem a = addMedia("a.mp4");
    const MediaItem b = addMedia("b.mp4");
    const MediaItem c = addMedia("c.mp4");
    QVERIFY(a.id > 0 && b.id > 0 && c.id > 0);

    // Re-adding an existing file must NOT insert a duplicate, but it must
    // still move the row to the front (a dropped folder whose videos are
    // already in the library should surface all of them at the top).
    bool inserted = true;
    QVERIFY(m_db->addMediaFileToFront(mediaPath("b.mp4"), {}, &inserted));
    QVERIFY(!inserted);

    auto all = m_db->getAllMedia();
    QCOMPARE(all.size(), std::size_t(3));
    QCOMPARE(all.front().id, b.id);

    // A brand-new file goes to the front as well and reports insertion.
    inserted = false;
    QVERIFY(m_db->addMediaFileToFront(mediaPath("d.mp4"), {}, &inserted));
    QVERIFY(inserted);

    all = m_db->getAllMedia();
    QCOMPARE(all.size(), std::size_t(4));
    QCOMPARE(all.front().filePath, mediaPath("d.mp4"));
    QCOMPARE(all[1].id, b.id);
}

void VideoPlayerCoreTests::droppedBatchesKeepOrderAndExistingMetadata()
{
    const MediaItem first = addMedia("drop-first.mp4", mediaPath("custom.jpg"));
    const MediaItem last = addMedia("drop-last.mp4");
    const MediaItem untouched = addMedia("untouched.mp4");
    QVERIFY(first.id > 0 && last.id > 0 && untouched.id > 0);
    QVERIFY(m_db->updateMetadata(first.id, 92, "keep this memo"));
    QVERIFY(m_db->setResumePos(first.id, 24.5));
    const int bookmark = m_db->addBookmark(first.id, 8.25, "chapter");
    QVERIFY(bookmark > 0);

    DatabaseManager importer;
    QVERIFY(importer.initialize(m_db->databasePath()));
    ImportState state;
    const QString second = mediaPath("drop-second.mp4");
    const QString third = mediaPath("drop-third.mp4");
    QVERIFY(importer.importBatch({{first.filePath, mediaPath("drop-first_index.jpg")},
                                  {second, mediaPath("drop-second_index.jpg")}}, true, state));
    const qint64 group = state.group;
    QVERIFY(group > 0);

    // Another connection opens a video between commits. The second batch
    // must stay behind the first batch and the newer independent request.
    const MediaItem newer = addMedia("newer.mp4");
    QVERIFY(newer.id > 0);
    QVERIFY(importer.importBatch({{third, {}}, {last.filePath, {}}}, true, state));
    QCOMPARE(state.group, group);
    QCOMPARE(state.firstPath, first.filePath);
    QCOMPARE(state.added, qint64{2});
    QCOMPARE(state.existing, qint64{2});
    QCOMPARE(state.paired, qint64{1});

    const auto all = m_db->getAllMedia();
    QCOMPARE(all.size(), std::size_t{6});
    QCOMPARE(all[0].id, newer.id);
    QCOMPARE(all[1].id, first.id);
    QCOMPARE(all[2].filePath, second);
    QCOMPARE(all[3].filePath, third);
    QCOMPARE(all[4].id, last.id);
    QCOMPARE(all[5].id, untouched.id);
    const auto matches = m_db->searchMedia("drop-");
    QCOMPARE(matches.size(), std::size_t{4});
    for (std::size_t i = 0; i < matches.size(); ++i)
        QCOMPARE(matches[i].id, all[i + 1].id);

    QCOMPARE(all[1].rating, 92);
    QCOMPARE(all[1].memo, QString("keep this memo"));
    QCOMPARE(all[1].thumbnailPath, first.thumbnailPath);
    QCOMPARE(all[1].dateAdded, first.dateAdded);
    QCOMPARE(all[1].resumePos, 24.5);
    const auto marks = m_db->getBookmarks(first.id);
    QCOMPARE(marks.size(), std::size_t{1});
    QCOMPARE(marks.front().id, bookmark);
    QCOMPARE(marks.front().position, 8.25);
    QCOMPARE(marks.front().note, QString("chapter"));
}

void VideoPlayerCoreTests::failedImportRollsBackOnlyTheCurrentBatch()
{
    const MediaItem older = addMedia("older.mp4");
    const MediaItem newer = addMedia("newer.mp4");
    QVERIFY(older.id > 0 && newer.id > 0);

    const QString connection = QUuid::createUuid().toString(QUuid::WithoutBraces);
    {
        QSqlDatabase control = QSqlDatabase::addDatabase("QSQLITE", connection);
        control.setDatabaseName(m_db->databasePath());
        QVERIFY(control.open());
        QSqlQuery query(control);
        QVERIFY(query.exec(
            "CREATE TRIGGER reject_import BEFORE INSERT ON media_files "
            "WHEN NEW.title = 'blocked' BEGIN SELECT RAISE(ABORT, 'test failure'); END"));
    }
    QSqlDatabase::removeDatabase(connection);

    ImportState state;
    const QString kept = mediaPath("kept.mp4");
    QVERIFY(m_db->importBatch({{kept, {}}}, true, state));
    const ImportState before = state;

    // Abort after both a promotion and an insert. Neither the playlist
    // order nor the counters may reflect this partially processed batch.
    const QString pending = mediaPath("pending.mp4");
    const QString blocked = mediaPath("blocked.mp4");
    QVERIFY(!m_db->importBatch({{older.filePath, {}},
                                {pending, mediaPath("pending_index.jpg")},
                                {blocked, {}}}, true, state));
    QCOMPARE(state.group, before.group);
    QCOMPARE(state.firstPath, before.firstPath);
    QCOMPARE(state.added, before.added);
    QCOMPARE(state.existing, before.existing);
    QCOMPARE(state.paired, before.paired);
    const auto all = m_db->getAllMedia();
    QCOMPARE(all.size(), std::size_t{3});
    QCOMPARE(all[0].filePath, kept);
    QCOMPARE(all[1].id, newer.id);
    QCOMPARE(all[2].id, older.id);

    // A fresh transaction can resume the same group after the rollback.
    QVERIFY(m_db->importBatch({{pending, {}}}, true, state));
    QCOMPARE(state.added, qint64{2});
    const auto retried = m_db->getAllMedia();
    QCOMPARE(retried.size(), std::size_t{4});
    QCOMPARE(retried[0].filePath, kept);
    QCOMPARE(retried[1].filePath, pending);
}

void VideoPlayerCoreTests::metadataUpdateIsAtomic()
{
    const MediaItem item = addMedia("metadata.mkv");
    QVERIFY(item.id > 0);

    const QString injectionText =
        QStringLiteral("memo'); DROP TABLE media_files; --");
    QVERIFY(m_db->updateMetadata(item.id, 87, injectionText));

    auto updated = m_db->getMediaById(item.id);
    QVERIFY(updated.has_value());
    QCOMPARE(updated->rating, 87);
    QCOMPARE(updated->memo, injectionText);

    // The CHECK constraint must reject the entire statement: memo cannot be
    // partially changed when the rating is invalid.
    QVERIFY(!m_db->updateMetadata(item.id, 101, "must not be stored"));
    updated = m_db->getMediaById(item.id);
    QVERIFY(updated.has_value());
    QCOMPARE(updated->rating, 87);
    QCOMPARE(updated->memo, injectionText);
    QVERIFY(!m_db->updateMetadata(item.id + 9999, 10, "missing row"));
}

void VideoPlayerCoreTests::bookmarksFollowMediaLifetime()
{
    const MediaItem item = addMedia("bookmarks.webm");
    QVERIFY(item.id > 0);

    QVERIFY(m_db->addBookmark(item.id, 12.5, "later") > 0);
    QVERIFY(m_db->addBookmark(item.id, 5.0, "first") > 0);
    QCOMPARE(m_db->addBookmark(item.id + 9999, 1.0, "orphan"), -1);

    const auto marks = m_db->getBookmarks(item.id);
    QCOMPARE(marks.size(), std::size_t{2});
    QCOMPARE(marks[0].position, 5.0);
    QCOMPARE(marks[0].note, QString("first"));
    QCOMPARE(marks[1].position, 12.5);

    QVERIFY(m_db->removeMediaFile(item.id));
    QVERIFY(!m_db->getMediaById(item.id).has_value());
    QVERIFY(m_db->getBookmarks(item.id).empty());
    QVERIFY(!m_db->removeMediaFile(item.id));
}

void VideoPlayerCoreTests::clearingPlaylistRemovesHiddenEntriesButPreservesFiles()
{
    const QByteArray contents("original file contents");
    const QString thumbnailPath = mediaPath("thumbnail.png");
    const QStringList paths = { mediaPath("visible.mp4"),
                                mediaPath("hidden.mp4"), thumbnailPath };
    for (const QString& path : paths)
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(contents), qint64(contents.size()));
    }

    const MediaItem visible = addMedia("visible.mp4", thumbnailPath);
    const MediaItem hidden = addMedia("hidden.mp4");
    QVERIFY(visible.id > 0 && hidden.id > 0);
    QVERIFY(m_db->updateMetadata(visible.id, 90, "memo"));
    QVERIFY(m_db->addBookmark(visible.id, 10.0, "first") > 0);
    QVERIFY(m_db->addBookmark(hidden.id, 20.0, "second") > 0);

    PlaylistModel model;
    model.loadFromDatabase(*m_db);
    model.setFilter("visible");
    model.setMinRating(80);
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(model.totalItemCount(), 2);
    model.setFilter("no matches");
    QCOMPARE(model.rowCount(), 0);
    QCOMPARE(model.totalItemCount(), 2);

    QVERIFY(m_db->clearPlaylist());
    QVERIFY(m_db->getAllMedia().empty());
    QVERIFY(m_db->getBookmarks(visible.id).empty());
    QVERIFY(m_db->getBookmarks(hidden.id).empty());
    model.loadFromDatabase(*m_db);
    QCOMPARE(model.totalItemCount(), 0);
    model.setFilter({});
    model.setMinRating(0);
    QCOMPARE(model.rowCount(), 0);

    for (const QString& path : paths)
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), contents);
    }
    QVERIFY(m_db->clearPlaylist()); // Empty libraries are also safe to clear.
    const MediaItem readded = addMedia("visible.mp4");
    // IDs must not be reused while old asynchronous thumbnail jobs wind down.
    QVERIFY(readded.id > hidden.id);
    QVERIFY(m_db->getBookmarks(readded.id).empty());
}

void VideoPlayerCoreTests::clearingPlaylistRollsBackOnFailure()
{
    const MediaItem first = addMedia("first.mp4");
    const MediaItem second = addMedia("second.mp4");
    QVERIFY(first.id > 0 && second.id > 0);
    QVERIFY(m_db->addBookmark(first.id, 5.0, "keep first") > 0);
    QVERIFY(m_db->addBookmark(second.id, 6.0, "keep second") > 0);

    // Fail the media delete after the bookmark delete has already run, so
    // this verifies rollback of the complete operation, not just one query.
    const QString connection = QUuid::createUuid().toString(QUuid::WithoutBraces);
    {
        QSqlDatabase control = QSqlDatabase::addDatabase("QSQLITE", connection);
        control.setDatabaseName(m_tempDir->filePath("library.sqlite"));
        QVERIFY(control.open());
        QSqlQuery query(control);
        QVERIFY(query.exec(QString(
            "CREATE TRIGGER prevent_clear BEFORE DELETE ON media_files "
            "WHEN OLD.id = %1 BEGIN SELECT RAISE(ABORT, 'test failure'); END")
            .arg(second.id)));
    }
    QSqlDatabase::removeDatabase(connection);

    QVERIFY(!m_db->clearPlaylist());
    QCOMPARE(m_db->getAllMedia().size(), std::size_t{2});
    QVERIFY(m_db->getMediaById(first.id).has_value());
    QVERIFY(m_db->getMediaById(second.id).has_value());
    QCOMPARE(m_db->getBookmarks(first.id).size(), std::size_t{1});
    QCOMPARE(m_db->getBookmarks(second.id).size(), std::size_t{1});
}

void VideoPlayerCoreTests::removalUndoRestoresSelectedAndHiddenRows()
{
    const auto a = addMedia("a.mp4");
    const auto b = addMedia("b.mp4");
    const auto c = addMedia("c.mp4");
    QVERIFY(m_db->updateMetadata(b.id, 80, "memo"));
    QVERIFY(m_db->updateThumbnail(b.id, "sheet.jpg", true));
    QVERIFY(m_db->setResumePos(b.id, 123.0));
    QVERIFY(m_db->addBookmark(b.id, 7.25, "note") > 0);
    const auto before = m_db->getAllMedia();
    QVERIFY(!m_db->removeMediaFiles({}));
    QVERIFY(m_db->removeMediaFiles({a.id, b.id}));
    QCOMPARE(m_db->getAllMedia().size(), std::size_t{1});
    QVERIFY(m_db->getMediaById(c.id));
    QVERIFY(m_db->getBookmarks(b.id).empty());
    QVERIFY(m_db->undoRemoval());
    QVERIFY(m_db->clearPlaylist());
    QVERIFY(m_db->undoRemoval());
    const auto restored = m_db->getAllMedia();
    QCOMPARE(restored.size(), before.size());
    for (std::size_t i = 0; i < before.size(); ++i)
        QCOMPARE(restored[i].id, before[i].id);
    const auto row = m_db->getMediaById(b.id);
    QVERIFY(row.has_value());
    QCOMPARE(row->rating, 80);
    QCOMPARE(row->memo, QString("memo"));
    QVERIFY(row->isIndexSheet);
    QCOMPARE(row->resumePos, 123.0);
    const auto marks = m_db->getBookmarks(b.id);
    QCOMPARE(marks.size(), std::size_t{1});
    QCOMPARE(marks.front().position, 7.25);
    QCOMPARE(marks.front().note, QString("note"));
    QVERIFY(m_db->clearPlaylist());
    m_db->discardRemoval();
    QVERIFY(!m_db->undoRemoval());
    QVERIFY(m_db->getAllMedia().empty());
}

void VideoPlayerCoreTests::removalUndoDoesNotOverwriteNewerImports()
{
    const auto a = addMedia("first.mp4");
    const auto b = addMedia("second.mp4");
    QVERIFY(m_db->removeMediaFiles({a.id, b.id}));
    const auto newer = addMedia("second.mp4");
    QVERIFY(m_db->updateMetadata(newer.id, 99, "new"));
    QVERIFY(!m_db->undoRemoval());
    QVERIFY(!m_db->getMediaById(a.id));
    const auto item = m_db->getMediaByPath(b.filePath);
    QVERIFY(item.has_value());
    QCOMPARE(item->id, newer.id);
    QCOMPARE(item->memo, QString("new"));
}

void VideoPlayerCoreTests::legacyDatabaseIsMigrated()
{
    const QString legacyPath = m_tempDir->filePath("legacy.sqlite");
    const QString connection =
        QUuid::createUuid().toString(QUuid::WithoutBraces);

    {
        QSqlDatabase legacy = QSqlDatabase::addDatabase("QSQLITE", connection);
        legacy.setDatabaseName(legacyPath);
        QVERIFY(legacy.open());

        QSqlQuery q(legacy);
        QVERIFY(q.exec(R"SQL(
            CREATE TABLE media_files (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                title TEXT NOT NULL,
                file_path TEXT UNIQUE NOT NULL,
                thumbnail_path TEXT NOT NULL DEFAULT '',
                rating INTEGER NOT NULL DEFAULT 0,
                memo TEXT NOT NULL DEFAULT '',
                date_added TEXT NOT NULL DEFAULT (datetime('now','localtime'))
            )
        )SQL"));
        q.prepare("INSERT INTO media_files (title, file_path) VALUES (?, ?)");
        q.addBindValue("Legacy");
        q.addBindValue(mediaPath("legacy.mp4"));
        QVERIFY(q.exec());

        legacy.close();
    }
    QSqlDatabase::removeDatabase(connection);

    DatabaseManager migrated;
    QVERIFY(migrated.initialize(legacyPath));
    const auto item = migrated.getMediaByPath(mediaPath("legacy.mp4"));
    QVERIFY(item.has_value());
    QCOMPARE(item->resumePos, 0.0);
    QVERIFY(migrated.setResumePos(item->id, 42.25));
    QCOMPARE(migrated.getMediaById(item->id)->resumePos, 42.25);
}

void VideoPlayerCoreTests::playlistFilteringAndUpdatesStayConsistent()
{
    MediaItem alpha = addMedia("Alpha.mp4");
    MediaItem beta = addMedia("Beta.mp4");
    QVERIFY(alpha.id > 0);
    QVERIFY(beta.id > 0);
    QVERIFY(m_db->updateMetadata(alpha.id, 90, "favorite"));
    QVERIFY(m_db->updateMetadata(beta.id, 20, "later"));

    PlaylistModel model;
    QAbstractItemModelTester modelTester(
        &model, QAbstractItemModelTester::FailureReportingMode::QtTest);
    model.loadFromDatabase(*m_db);
    QCOMPARE(model.rowCount(), 2);

    model.setPlaybackState(alpha.id, 0.42);
    const QModelIndex playingIndex = model.index(model.rowForId(alpha.id));
    const QString playingLabel = model.data(playingIndex).toString();
    QVERIFY(playingLabel.startsWith(QStringLiteral("▶")));
    QVERIFY(playingLabel.contains(QStringLiteral("★ 90")));
    QVERIFY(playingLabel.contains(QStringLiteral("42%")));
    QVERIFY(model.data(
        playingIndex,
        static_cast<int>(PlaylistModel::MediaRole::IsPlaying)).toBool());
    QCOMPARE(model.data(
        playingIndex,
        static_cast<int>(PlaylistModel::MediaRole::PlaybackProgress)).toInt(),
        42);
    QVERIFY(qvariant_cast<QFont>(
        model.data(playingIndex, Qt::FontRole)).bold());

    model.setPlaybackState(0, -1.0);
    QVERIFY(!model.data(
        playingIndex,
        static_cast<int>(PlaylistModel::MediaRole::IsPlaying)).toBool());
    QCOMPARE(model.data(
        playingIndex,
        static_cast<int>(PlaylistModel::MediaRole::PlaybackProgress)).toInt(),
        -1);

    model.setFilter("ALPHA");
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(model.data(model.index(0),
                        static_cast<int>(PlaylistModel::MediaRole::Id)).toInt(),
             alpha.id);

    model.setMinRating(95);
    QCOMPARE(model.rowCount(), 0);
    model.setMinRating(80);
    QCOMPARE(model.rowCount(), 1);

    model.setFilter({});
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(model.rowForId(beta.id), -1);

    alpha = *m_db->getMediaById(alpha.id);
    alpha.title = "Renamed locally";
    model.updateItem(alpha);
    model.setFilter("renamed");
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(model.itemAt(0)->id, alpha.id);
    QVERIFY(!model.itemAt(-1).has_value());
}

void VideoPlayerCoreTests::navigationStillUsesAHiddenPlayingItem()
{
    const auto after = addMedia("after.mp4");
    const auto playing = addMedia("playing.mp4");
    const auto before = addMedia("before.mp4");
    for (const auto& item : {before, playing, after})
        QVERIFY(m_db->updateRating(item.id, 90));

    PlaylistModel model;
    model.loadFromDatabase(*m_db);
    model.setMinRating(80);
    QCOMPARE(model.adjacentRow(playing.id, true), 2);
    auto updated = model.itemAt(1);
    QVERIFY(updated && updated->id == playing.id);
    updated->rating = 20;
    model.updateItem(*updated, false);

    QCOMPARE(model.rowForId(playing.id), -1);
    QCOMPARE(model.adjacentRow(playing.id, true), model.rowForId(after.id));
    QCOMPARE(model.adjacentRow(playing.id, false), model.rowForId(before.id));
    QCOMPARE(model.adjacentRow(after.id, true), -1);
    QCOMPARE(model.adjacentRow(before.id, false), -1);
}

void VideoPlayerCoreTests::thumbnailKindSurvivesPathReuse()
{
    const auto movie = addMedia("clip.mp4", mediaPath("clip_index.jpg"));
    QVERIFY(movie.isIndexSheet);
    const QString path = mediaPath("1.jpg");
    QVERIFY(m_db->updateThumbnail(movie.id, path, true));
    const auto sheet = m_db->getMediaById(movie.id);
    QVERIFY(sheet && sheet->isIndexSheet);
    QVERIFY(m_db->updateThumbnail(movie.id, path));
    const auto still = m_db->getMediaById(movie.id);
    QVERIFY(still && !still->isIndexSheet);

    // An explicit import wins even when its file name resembles a sheet.
    QVERIFY(m_db->updateThumbnail(movie.id, movie.thumbnailPath, false));
    const auto imported = m_db->getMediaById(movie.id);
    QVERIFY(imported && !imported->isIndexSheet);
}

void VideoPlayerCoreTests::thumbnailCacheRefreshesAnOverwrittenPath()
{
    const QString thumbnailPath = m_tempDir->filePath("thumbnail.png");
    QImage red(16, 9, QImage::Format_RGB32);
    red.fill(Qt::red);
    QVERIFY(red.save(thumbnailPath));

    const MediaItem item = addMedia("thumbnail.mp4", thumbnailPath);
    QVERIFY(item.id > 0);

    PlaylistModel model;
    model.loadFromDatabase(*m_db);
    const auto centerColor = [&model] {
        const QPixmap pixmap = qvariant_cast<QPixmap>(
            model.data(model.index(0), Qt::DecorationRole));
        return pixmap.isNull() ? QColor{} : pixmap.toImage().pixelColor(
            pixmap.width() / 2, pixmap.height() / 2);
    };
    // DecorationRole returns a placeholder while the worker reads the image.
    QTRY_COMPARE(centerColor(), QColor(Qt::red));

    QImage blue(16, 9, QImage::Format_RGB32);
    blue.fill(Qt::blue);
    QVERIFY(blue.save(thumbnailPath));
    model.updateItem(item); // same path, new file contents

    QTRY_COMPARE(centerColor(), QColor(Qt::blue));
}

QTEST_MAIN(VideoPlayerCoreTests)
#include "VideoPlayerCoreTests.moc"
