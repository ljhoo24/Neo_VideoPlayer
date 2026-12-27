#include "MediaImportJob.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QSet>
#include <utility>

namespace
{
constexpr std::size_t kBatchSize = 64;

const QStringList& videoExtensions()
{
    static const QStringList extensions = {
        "mp4", "mkv", "avi", "mov", "wmv", "flv", "webm",
        "m4v", "ts", "m2ts", "mpg", "mpeg", "3gp", "ogv"
    };
    return extensions;
}
}

QString MediaImportJob::videoFileDialogFilter()
{
    QStringList globs;
    for (const QString& extension : videoExtensions())
        globs << ("*." + extension);
    return "영상 파일 (" + globs.join(' ') + ");;모든 파일 (*)";
}

bool MediaImportJob::isVideoFile(const QString& path)
{
    return videoExtensions().contains(QFileInfo(path).suffix(), Qt::CaseInsensitive);
}

QString MediaImportJob::findIndexSheetFor(const QString& videoPath, const QThread* job)
{
    const QFileInfo fi(videoPath);
    for (const auto& name : { fi.fileName(), fi.completeBaseName() })
    {
        const QString base = fi.absolutePath() + '/' + name + "_index";
        for (const char* suffix : { ".jpg", ".jpeg", ".png", ".bmp", ".webp" })
        {
            if (job && job->isInterruptionRequested())
                return {};
            const QString candidate = base + QLatin1String(suffix);
            if (!QFileInfo(candidate).isFile())
                continue;
            if (name == fi.completeBaseName())
            {
                // A shared stem is ambiguous. Prefer <name.ext>_index.jpg above.
                for (const auto& ext : videoExtensions())
                    if (ext.compare(fi.suffix(), Qt::CaseInsensitive) != 0
                        && QFileInfo(fi.absolutePath() + '/' + name + '.' + ext).isFile())
                        return {};
            }
            return candidate;
        }
    }
    return {};
}

MediaImportJob::MediaImportJob(QString dbPath, QStringList inputs,
                               Source source, QObject* parent)
    : QThread(parent), m_dbPath(std::move(dbPath)),
      m_inputs(std::move(inputs)), m_source(source)
{
}

MediaImportJob::~MediaImportJob()
{
    // Normal close is deferred by MainWindow until finished. Also protect
    // forced application teardown when no more UI events can be delivered.
    requestInterruption();
    wait();
}

MediaImportJob::Progress MediaImportJob::progress() const
{
    QMutexLocker lock(&m_mutex);
    return m_progress;
}

void MediaImportJob::publish(const Progress& progress)
{
    QMutexLocker lock(&m_mutex);
    m_progress = progress;
}

void MediaImportJob::run()
{
    Progress report;
    DatabaseManager db;
    const bool play = m_source == Source::PlayerDrop || m_source == Source::Open;
    const bool promote = play || m_source == Source::PlaylistDrop;
    report.databaseError = m_dbPath.isEmpty() || !db.initialize(m_dbPath);
    if (report.databaseError && !play)
    {
        publish(report);
        return;
    }

    std::vector<MediaCandidate> batch;
    batch.reserve(kBatchSize);
    QSet<QString> seen;
    const auto flush = [&] {
        if (batch.empty() || isInterruptionRequested())
            return;
        if (!db.importBatch(batch, promote, report.committed))
        {
            // The entire batch rolled back. Stop instead of retrying every
            // subsequent file against a locked or full database.
            report.failed += static_cast<qint64>(batch.size());
            report.databaseError = true;
        }
        batch.clear();
        publish(report);
    };
    const auto stop = [&] {
        // A video drop still opens the first playable file without a DB.
        return isInterruptionRequested() ||
               (report.databaseError && (!play || !report.firstVideo.isEmpty()));
    };
    const auto visit = [&](const QFileInfo& file) {
        if (m_source != Source::Files && m_source != Source::Open &&
            !videoExtensions().contains(file.suffix(), Qt::CaseInsensitive))
            return;

        ++report.scanned;
        const QString path = QDir::cleanPath(file.absoluteFilePath());
        if (!file.isFile() || !file.isReadable())
            ++report.failed;
        else if (seen.contains(path))
            ++report.repeated;
        else
        {
            seen.insert(path);
            if (report.firstVideo.isEmpty())
                report.firstVideo = path;
            if (!stop())
            {
                // No filesystem probes while holding SQLite's write lock.
                batch.push_back({path, findIndexSheetFor(path, this), file.size()});
                if (batch.size() >= kBatchSize ||
                    (play && report.committed.firstPath.isEmpty()))
                    flush();
            }
        }
        publish(report);
    };

    for (const QString& path : m_inputs)
    {
        if (stop())
            break;
        const QFileInfo root(path);
        if (!root.exists())
        {
            ++report.scanned;
            ++report.failed;
            publish(report);
            continue;
        }
        if (!root.isDir())
        {
            visit(root);
            continue;
        }
        if (!root.isReadable())
        {
            ++report.scanned;
            ++report.failed;
            publish(report);
            continue;
        }
        // Checking interruption between directory entries also lets the
        // user cancel a traversal containing no matching video files.
        QDirIterator it(path, QDir::AllEntries | QDir::NoDotAndDotDot,
                        QDirIterator::Subdirectories | QDirIterator::FollowSymlinks);
        while (!stop() && it.hasNext())
        {
            const QFileInfo file = it.nextFileInfo();
            if (!file.isDir())
                visit(file);
            else if (!file.isReadable())
            {
                ++report.scanned;
                ++report.failed;
                publish(report);
            }
        }
    }
    if (!stop())
        flush();
    report.cancelled = isInterruptionRequested();
    publish(report);
}
