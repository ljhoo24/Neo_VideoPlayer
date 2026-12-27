#pragma once

#include "DatabaseManager.h"

#include <QMutex>
#include <QStringList>
#include <QThread>

// One job owns its input paths and creates/destroys its SQLite connection
// inside run(). The UI polls a small snapshot, never a worker-owned model.
class MediaImportJob final : public QThread
{
public:
    enum class Source { Files, Open, Folder, PlaylistDrop, PlayerDrop };

    struct Progress
    {
        ImportState committed;
        qint64 scanned{0};
        qint64 repeated{0};
        qint64 failed{0};
        bool databaseError{false};
        bool cancelled{false};
        QString firstVideo;
    };

    MediaImportJob(QString dbPath, QStringList inputs, Source source, QObject* parent);
    ~MediaImportJob() override;

    [[nodiscard]] Progress progress() const;
    [[nodiscard]] static QString videoFileDialogFilter();
    [[nodiscard]] static bool isVideoFile(const QString& path);
    [[nodiscard]] static QString findIndexSheetFor(const QString& videoPath,
                                                   const QThread* job = nullptr);

private:
    void run() override;
    void publish(const Progress& progress);

    const QString m_dbPath;
    const QStringList m_inputs;
    const Source m_source;
    mutable QMutex m_mutex;
    Progress m_progress;
};
