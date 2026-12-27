#include "MainWindow.h"

#include <QAction>
#include <QFileDialog>
#include <QFileInfo>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QSettings>
#include <QSpinBox>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTimer>

void MainWindow::onAddFiles()
{
    chooseFiles(false);
}

void MainWindow::chooseFiles(bool play)
{
    // Remember the last directory the user opened.  Falls back to the
    // system Movies folder the very first time.
    QSettings s;
    const QString defaultDir =
        QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    const QString startDir =
        s.value("dialog/lastAddDir", defaultDir).toString();

    const QStringList files = QFileDialog::getOpenFileNames(
        this,
        play ? "영상 파일 열기" : "재생목록에 영상 추가",
        startDir,
        MediaImportJob::videoFileDialogFilter()
    );

    if (files.isEmpty())
        return;

    // Persist the folder of the first selected file so the next open
    // dialog lands in the same spot.
    s.setValue("dialog/lastAddDir", QFileInfo(files.first()).absolutePath());

    startImport(files, play ? MediaImportJob::Source::Open : MediaImportJob::Source::Files);
}

void MainWindow::onAddFolder()
{
    if (!m_db.isInitialized())
    {
        QMessageBox::critical(this, "재생목록 오류",
            "재생목록을 열지 못해 폴더를 추가할 수 없습니다.\n로그 파일을 확인하세요.\n" +
            QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) +
            "/app.log");
        return;
    }

    QSettings s;
    const QString defaultDir =
        QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    const QString startDir =
        s.value("dialog/lastFolderAddDir", defaultDir).toString();

    const QString folder = QFileDialog::getExistingDirectory(
        this,
        "폴더 선택 (하위 디렉토리까지 재귀 스캔)",
        startDir,
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);

    if (folder.isEmpty())
        return;

    s.setValue("dialog/lastFolderAddDir", folder);

    startImport({folder}, MediaImportJob::Source::Folder);
}

void MainWindow::setImportBusy(bool busy)
{
    // Prevent a simultaneous clear/remove from deleting in-flight rows.
    // Playback and metadata edits remain available during a scan.
    m_addButton->setEnabled(!busy);
    m_addFolderButton->setEnabled(!busy);
    m_removeButton->setEnabled(!busy);
    m_clearPlaylistButton->setEnabled(!busy && m_playlistModel->totalItemCount() > 0);
    m_welcomeOpen->setEnabled(!busy);
    m_welcomeFolder->setEnabled(!busy);
    m_actOpenFiles->setEnabled(!busy);
    m_actAddFiles->setEnabled(!busy);
    m_actAddFolder->setEnabled(!busy);
    m_actRemoveSelected->setEnabled(!busy);
    refreshLibraryUi();
}

void MainWindow::startImport(const QStringList& inputs, MediaImportJob::Source source)
{
    if (inputs.isEmpty() || m_importJob)
        return;

    const bool playFirst = source == MediaImportJob::Source::PlayerDrop
                        || source == MediaImportJob::Source::Open;
    const bool promote = playFirst || source == MediaImportJob::Source::PlaylistDrop;
    const QString dbPath = m_db.isInitialized() ? m_db.databasePath() : QString{};
    auto* job = new MediaImportJob(dbPath, inputs, source, this);
    m_importJob = job;
    setImportBusy(true);

    auto* dialog = new QProgressDialog("영상 파일을 찾고 있습니다…", "취소", 0, 0, this);
    dialog->setWindowTitle("재생목록 등록");
    dialog->setWindowModality(Qt::NonModal);
    QTimer::singleShot(300, dialog, [dialog] { dialog->show(); });
    connect(dialog, &QProgressDialog::canceled, this, [this, job] {
        job->requestInterruption();
        statusBar()->showMessage("등록 중단 중… 이미 저장한 항목은 유지됩니다.");
    });

    const auto summary = [promote](const MediaImportJob::Progress& p) {
        const auto& rows = p.committed;
        QString result = QString("검색 %1개 · 추가 %2개 (시트 %3개) · 중복 %4개 · 실패 %5개")
            .arg(p.scanned).arg(rows.added).arg(rows.paired)
            .arg(rows.existing + p.repeated).arg(p.failed);
        if (promote && rows.existing > 0)
            result += QString(" · 기존 %1개 맨 위로 이동").arg(rows.existing);
        return result;
    };

    // A player drop commits its first video immediately. Start it once,
    // even if the rest of a network folder takes minutes to enumerate.
    auto* timer = new QTimer(dialog);
    const auto shouldPlay = [this, playFirst, revision = m_playbackRevision] {
        return playFirst && !m_closeAfterImport && revision == m_playbackRevision;
    };
    const auto playRegistered = [this, shouldPlay](const MediaImportJob::Progress& p) {
        if (!shouldPlay() || p.committed.firstPath.isEmpty() || p.cancelled)
            return;
        const auto item = m_db.getMediaByPath(p.committed.firstPath);
        if (!item)
            return;
        resetLibraryFilters();
        refreshPlaylist();
        const int row = m_playlistModel->rowForId(item->id);
        if (row >= 0)
            playItemAtRow(row);
    };
    const auto firstHandled = std::make_shared<bool>(false);
    connect(timer, &QTimer::timeout, this, [job, dialog, summary, playRegistered, firstHandled] {
        if (dialog->wasCanceled())
            return;
        const auto p = job->progress();
        dialog->setLabelText(summary(p));
        if (!*firstHandled && !p.committed.firstPath.isEmpty())
        {
            *firstHandled = true;
            playRegistered(p);
        }
    });
    connect(job, &QThread::finished, this,
            [this, job, dialog, timer, summary, playRegistered, shouldPlay, firstHandled] {
        timer->stop();
        const auto p = job->progress();
        const bool cancelled = p.cancelled || dialog->wasCanceled() || m_closeAfterImport;
        dialog->hide();
        dialog->deleteLater();
        job->deleteLater();
        m_importJob = nullptr;
        setImportBusy(false);

        if (!cancelled && shouldPlay() && !*firstHandled && !p.committed.firstPath.isEmpty())
            playRegistered(p);
        else if (!p.committed.firstPath.isEmpty())
            refreshPlaylist();
        else if (!cancelled && shouldPlay() && p.databaseError && !p.firstVideo.isEmpty())
            openExternalFile(p.firstVideo);

        const QString outcome = p.databaseError ? "DB 오류로 중단" :
                                cancelled ? "등록 중단" : "등록 완료";
        QString message = outcome + " · " + summary(p);
        if (p.committed.added > 0 && m_playlistModel->rowCount() < m_playlistModel->totalItemCount())
            message += " · 필터로 숨겨진 항목이 있습니다.";
        statusBar()->showMessage(message, 10000);
        if (m_closeAfterImport)
        {
            m_closeAfterImport = false;
            close();
        }
    }, Qt::QueuedConnection);
    timer->start(150);
    job->start();
}
