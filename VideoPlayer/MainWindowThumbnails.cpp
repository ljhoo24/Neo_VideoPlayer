#include "MainWindow.h"
#include "IndexSheetGenerator.h"
#include "MpvPlayerWidget.h"

#include <QDir>
#include <QApplication>
#include <QClipboard>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QMessageBox>
#include <QListView>
#include <QMenu>
#include <QProcess>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTimer>
#include <QUuid>

// Copy a completed capture into place without exposing a partially-written
// thumbnail to the model/view. QSaveFile commits by atomic rename where the
// platform supports it and leaves the previous thumbnail intact on failure.
static bool replaceFileAtomically(const QString& source,
                                  const QString& destination)
{
    QFile input(source);
    if (!input.open(QIODevice::ReadOnly))
        return false;

    QSaveFile output(destination);
    if (!output.open(QIODevice::WriteOnly))
        return false;

    constexpr qint64 chunkSize = 256 * 1024;
    while (!input.atEnd())
    {
        const QByteArray chunk = input.read(chunkSize);
        if (chunk.isEmpty() && input.error() != QFileDevice::NoError)
            return false;
        if (output.write(chunk) != chunk.size())
            return false;
    }

    return output.commit();
}

// ============================================================
// Slot — thumbnail screenshot
// ============================================================

void MainWindow::onTakeScreenshot()
{
    startCapture(CaptureAction::Cover);
}

void MainWindow::startCapture(CaptureAction action)
{
    if (m_screenshotPending)
    {
        statusBar()->showMessage("이미 캡처가 진행 중입니다", 2500);
        return;
    }

    const bool needsEntry = action == CaptureAction::Cover || action == CaptureAction::Edit;
    if (!m_mpvWidget->hasFile() || (needsEntry && (!m_playingItem || !isLoadedItem(m_playingItem->id))))
    {
        QMessageBox::information(this, "선택 없음",
            "먼저 영상을 재생하세요.");
        return;
    }

    // Bind every asynchronous step to the item that is actually playing.
    // Playlist selection can change freely while mpv writes the image.
    const int mediaId = m_playingItem ? m_playingItem->id : 0;
    const QString videoPath = m_mpvWidget->currentFilePath();
    if (action == CaptureAction::Edit && !QFileInfo(QSettings().value("tools/imageEditor").toString()).isExecutable())
    {
        configureImageEditor();
        if (!QFileInfo(QSettings().value("tools/imageEditor").toString()).isExecutable()
            || !isLoadedItem(mediaId))
            return;
    }

    const QString thumbDir = QStandardPaths::writableLocation(
        QStandardPaths::AppDataLocation) + "/thumbnails";
    if (!QDir().mkpath(thumbDir))
    {
        QMessageBox::warning(this, "저장 실패",
            "썸네일 저장 폴더를 만들지 못했습니다.");
        return;
    }

    const QString finalPath = QString("%1/%2-cover.jpg")
        .arg(thumbDir)
        .arg(mediaId);
    const QString temporaryPath = QString("%1/%2-capture-%3.%4")
        .arg(thumbDir)
        .arg(mediaId)
        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces))
        .arg(action == CaptureAction::Cover ? "jpg" : "png");

    m_screenshotPending = true;
    m_screenshotButton->setEnabled(false);
    statusBar()->showMessage("현재 프레임 캡처 중…", 0);

    if (!m_mpvWidget->takeScreenshot(temporaryPath))
    {
        m_screenshotPending = false;
        m_screenshotButton->setEnabled(true);
        statusBar()->clearMessage();
        QMessageBox::warning(this, "캡처 실패",
            "mpv가 스크린샷 명령을 처리하지 못했습니다.");
        return;
    }

    pollScreenshotResult(mediaId, videoPath, temporaryPath, finalPath, 0, action);
}

void MainWindow::pollScreenshotResult(int mediaId,
                                      const QString& expectedVideoPath,
                                      const QString& temporaryPath,
                                      const QString& finalPath,
                                      int attempt, CaptureAction action)
{
    const auto finish = [this]() {
        m_screenshotPending = false;
        m_screenshotButton->setEnabled(true);
        statusBar()->clearMessage();
    };

    if (!m_mpvWidget->hasFile()
        || !sameLocalPath(expectedVideoPath, m_mpvWidget->currentFilePath()))
    {
        QFile::remove(temporaryPath);
        finish();
        statusBar()->showMessage(
            "재생 파일이 바뀌어 캡처를 취소했습니다", 3000);
        return;
    }

    const QImage captured(temporaryPath);
    if (!captured.isNull())
    {
        if (action != CaptureAction::Cover)
        {
            finish();
            exportFrame(action, mediaId, expectedVideoPath, temporaryPath, captured);
            return;
        }
        const bool stored = replaceFileAtomically(temporaryPath, finalPath);
        QFile::remove(temporaryPath);

        if (!stored || !m_db.updateThumbnail(mediaId, finalPath))
        {
            finish();
            QMessageBox::warning(this, "저장 실패",
                "캡처한 썸네일을 안전하게 저장하지 못했습니다.");
            return;
        }

        applyThumbnailResult(mediaId);
        finish();
        statusBar()->showMessage("현재 프레임을 썸네일로 저장했습니다", 2500);
        return;
    }

    if (attempt >= 30)
    {
        QFile::remove(temporaryPath);
        finish();
        QMessageBox::warning(this, "캡처 실패",
            "스크린샷 파일 생성 시간이 초과되었습니다.");
        return;
    }

    QTimer::singleShot(100, this,
        [this, mediaId, expectedVideoPath, temporaryPath, finalPath, attempt, action]() {
            pollScreenshotResult(mediaId, expectedVideoPath, temporaryPath,
                                 finalPath, attempt + 1, action);
        });
}

void MainWindow::applyThumbnailResult(int mediaId)
{
    auto item = m_db.getMediaById(mediaId);
    if (!item.has_value())
        return;

    m_playlistModel->updateItem(*item);
    syncThumbnailFields(*item, true);
}

void MainWindow::syncThumbnailFields(const MediaItem& item, bool forceRefresh)
{
    const auto update = [&item, forceRefresh](std::optional<MediaItem>& target) {
        if (!target || target->id != item.id)
            return false;
        if (!forceRefresh && target->thumbnailPath == item.thumbnailPath
            && target->isIndexSheet == item.isIndexSheet && target->sheetPath == item.sheetPath)
            return false;
        target->thumbnailPath = item.thumbnailPath;
        target->isIndexSheet = item.isIndexSheet;
        target->sheetPath = item.sheetPath;
        return true;
    };
    if (update(m_currentItem))
        updateThumbnailDisplay(item.thumbnailPath);
    update(m_loadingItem);
    if (update(m_playingItem))
    {
        m_seekPreviewSheet = QPixmap();
        m_seekPreviewSheetPath.clear();
        refreshSeekPreviewSheet();
    }
}

// ============================================================
// Slot — import existing image as thumbnail
// ============================================================

void MainWindow::onImportThumbnail()
{
    if (!m_currentItem.has_value())
    {
        QMessageBox::information(this, "선택 없음",
            "먼저 재생목록에서 영상을 선택하세요.");
        return;
    }

    const int mediaId = m_currentItem->id;
    // Remember the last directory the user picked a thumbnail from.
    QSettings s;
    const QString defaultDir =
        QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    const QString startDir =
        s.value("dialog/lastThumbDir", defaultDir).toString();

    const QString src = QFileDialog::getOpenFileName(
        this,
        "썸네일 이미지 선택",
        startDir,
        "이미지 파일 (*.jpg *.jpeg *.png *.bmp *.webp);;모든 파일 (*)"
    );

    if (src.isEmpty())
        return;

    if (QImage(src).isNull())
    {
        QMessageBox::warning(this, "가져오기 실패",
            "선택한 파일을 이미지로 읽을 수 없습니다.");
        return;
    }

    s.setValue("dialog/lastThumbDir", QFileInfo(src).absolutePath());

    // 앱 전용 thumbnails 폴더에 복사 (원본 경로 의존성 제거)
    const QString thumbDir = QStandardPaths::writableLocation(
        QStandardPaths::AppDataLocation) + "/thumbnails";
    QDir().mkpath(thumbDir);

    const QString ext      = QFileInfo(src).suffix();
    const QString destPath = QString("%1/%2-cover.%3")
        .arg(thumbDir)
        .arg(mediaId)
        .arg(ext.isEmpty() ? "jpg" : ext);

    QString storedPath = destPath;
    // 같은 경로면 복사 불필요
    if (!sameLocalPath(src, destPath))
    {
        if (!replaceFileAtomically(src, destPath))
        {
            QMessageBox::warning(this, "복사 실패",
                "이미지 파일을 복사하지 못했습니다.\n원본 경로를 직접 사용합니다.");
            storedPath = src;
        }
    }

    if (!m_db.updateThumbnail(mediaId, storedPath))
    {
        QMessageBox::warning(this, "저장 실패",
            "썸네일 경로를 데이터베이스에 저장하지 못했습니다.");
        return;
    }
    applyThumbnailResult(mediaId);
}

void MainWindow::configureImageEditor()
{
    const QString path = QFileDialog::getOpenFileName(this, "ImageEditor 실행 파일 선택",
        QSettings().value("tools/imageEditor").toString(), "실행 파일 (*.exe)");
    if (!path.isEmpty() && QFileInfo(path).isFile() && QFileInfo(path).isExecutable())
        QSettings().setValue("tools/imageEditor", path);
}

void MainWindow::exportFrame(CaptureAction action, int mediaId, const QString& expectedPath,
                             const QString& temporaryPath, const QImage& frame)
{
    if (action == CaptureAction::Copy)
    {
        QApplication::clipboard()->setImage(frame);
        QFile::remove(temporaryPath);
        statusBar()->showMessage("현재 프레임을 복사했습니다", 2500);
        return;
    }
    if (action == CaptureAction::Save)
    {
        const auto folder = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        QFileDialog dialog(this, "현재 프레임 저장", folder, "PNG 이미지 (*.png)");
        dialog.setAcceptMode(QFileDialog::AcceptSave);
        dialog.setDefaultSuffix("png");
        dialog.selectFile(QFileInfo(expectedPath).completeBaseName() + "-frame.png");
        if (dialog.exec())
        {
            const auto dest = dialog.selectedFiles().value(0);
            if (!dest.endsWith(".png", Qt::CaseInsensitive) || sameLocalPath(expectedPath, dest)
                || !replaceFileAtomically(temporaryPath, dest))
                QMessageBox::warning(this, "저장 실패", "다른 PNG 파일 이름으로 다시 시도하세요.");
            else
                statusBar()->showMessage("현재 프레임을 PNG로 저장했습니다", 3000);
        }
        QFile::remove(temporaryPath);
        return;
    }

    // The editor owns its window independently and may outlive this player.
    // Do not parent the process to MainWindow (QProcess would kill it on exit).
    auto* editor = new QProcess;
    const QString output = temporaryPath + ".cover.png";
    connect(editor, &QProcess::finished, this,
        [this, output, mediaId, expectedPath](int code, QProcess::ExitStatus status) {
            if (code != 0 || status != QProcess::NormalExit)
            {
                QMessageBox::warning(this, "편집 실패", "ImageEditor가 정상적으로 종료되지 않았습니다.");
                return;
            }
            if (!QFileInfo::exists(output))
            {
                statusBar()->showMessage("편집을 마쳤습니다. 대표 이미지는 변경되지 않았습니다.", 3500);
                return;
            }
            const auto item = m_db.getMediaById(mediaId);
            if (!item || !sameLocalPath(item->filePath, expectedPath))
            {
                QMessageBox::warning(this, "적용 취소", "영상이 삭제되거나 경로가 변경되었습니다.");
                return;
            }
            if (QMessageBox::question(this, "대표 이미지 적용",
                    QStringLiteral("‘%1’의 대표 이미지로 편집 결과를 적용할까요?").arg(item->title))
                == QMessageBox::Yes)
                saveCover(mediaId, QImage(output));
        });
    connect(editor, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            QMessageBox::warning(this, "편집 실패", "ImageEditor 실행 파일을 다시 선택하세요.");
    });
    connect(editor, &QProcess::finished, editor, &QObject::deleteLater);
    connect(editor, &QProcess::errorOccurred, editor, [editor](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            editor->deleteLater();
    });
    const auto cleanup = [temporaryPath, output] {
        QFile::remove(temporaryPath);
        QFile::remove(output);
    };
    connect(editor, &QObject::destroyed, cleanup);
    connect(qApp, &QCoreApplication::aboutToQuit, editor, cleanup);
    editor->setStandardOutputFile(QProcess::nullDevice());
    editor->setStandardErrorFile(QProcess::nullDevice());
    editor->start(QSettings().value("tools/imageEditor").toString(),
                  {"--return-cover", temporaryPath});
}

void MainWindow::saveCover(int mediaId, const QImage& image)
{
    const auto dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/thumbnails";
    const auto dest = QStringLiteral("%1/%2-cover.png").arg(dir).arg(mediaId);
    QSaveFile file(dest);
    if (image.isNull() || !m_db.getMediaById(mediaId) || !QDir().mkpath(dir)
        || !file.open(QIODevice::WriteOnly) || !image.save(&file, "PNG")
        || !file.commit() || !m_db.updateThumbnail(mediaId, dest))
    {
        QMessageBox::warning(this, "저장 실패", "대표 이미지를 저장하지 못했습니다.");
        return;
    }
    applyThumbnailResult(mediaId);
    statusBar()->showMessage("대표 이미지를 변경했습니다", 3000);
}

bool MainWindow::sheetTargetSelected() const
{
    const auto current = m_playlistView->currentIndex();
    return m_currentItem && current.isValid() && m_playlistView->selectionModel()->isSelected(current)
        && current.data(static_cast<int>(PlaylistModel::MediaRole::Id)).toInt() == m_currentItem->id;
}

void MainWindow::addSheetActions(QMenu* menu)
{
    auto* open = menu->addAction("장면 보기…", this, &MainWindow::showSheetScenes);
    auto* attach = menu->addAction("기존 시트 연결…", this, [this] {
        if (!sheetTargetSelected() || m_indexSheetJob)
            return;
        const auto target = *m_currentItem;
        const auto path = QFileDialog::getOpenFileName(this, "4×3 시트 연결",
            QFileInfo(target.filePath).absolutePath(), "시트 이미지 (*.jpg *.jpeg *.png *.bmp *.webp)");
        if (path.isEmpty())
            return;
        const auto timing = SheetTiming::read(path, target.filePath);
        const QImage sheet(path);
        if (timing.invalid || sheet.isNull() || sheet.height() < 3 + qRound(sheet.width() * .05))
        {
            QMessageBox::warning(this, "연결 실패", "영상과 호환되는 시트와 시간 파일을 선택하세요.");
            return;
        }
        const auto note = timing.seconds.isEmpty()
            ? QStringLiteral("\n시간 파일이 없어 재생 중에만 추정 위치로 이동할 수 있습니다.")
            : QString();
        if (QMessageBox::question(this, "시트 연결",
                QStringLiteral("‘%1’에 ‘%2’을 연결할까요?%3")
                    .arg(target.title, QFileInfo(path).fileName(), note)) != QMessageBox::Yes)
            return;
        const auto item = m_db.getMediaById(target.id);
        if (!sheetTargetSelected() || m_currentItem->id != target.id || !item
            || item->filePath != target.filePath || !m_db.updateSheet(target.id, path))
        {
            QMessageBox::warning(this, "연결 실패", "영상의 시트 경로를 저장하지 못했습니다.");
            return;
        }
        applyThumbnailResult(target.id);
    });
    auto* restore = menu->addAction("전체 시트를 대표 이미지로", this, [this] {
        if (!sheetTargetSelected() || m_currentItem->sheetPath.isEmpty())
            return;
        const auto item = *m_currentItem;
        if (!QImage(item.sheetPath).isNull() && m_db.updateThumbnail(item.id, item.sheetPath, true))
            applyThumbnailResult(item.id);
        else
            QMessageBox::warning(this, "저장 실패", "시트 파일을 확인하세요.");
    });
    menu->addSeparator();
    auto* reuse = menu->addAction("선택한 영상의 시트 찾기 또는 생성", this, &MainWindow::onAutoThumbnail);
    auto* force = menu->addAction("선택한 영상의 시트 새로 만들기", this, [this] { queueSheets(true); });
    auto* stop = menu->addAction("생성 중지", this, &MainWindow::cancelAutoThumbnailJob);
    connect(menu, &QMenu::aboutToShow, this, [this, open, attach, restore, reuse, force, stop] {
        const bool current = sheetTargetSelected();
        const bool hasSheet = current && !m_currentItem->sheetPath.isEmpty();
        open->setEnabled(hasSheet);
        attach->setEnabled(current && !m_indexSheetJob);
        restore->setEnabled(hasSheet && !m_currentItem->isIndexSheet);
        const bool selected = m_playlistView->selectionModel()->hasSelection();
        reuse->setEnabled(!m_indexSheetJob && selected);
        force->setEnabled(!m_indexSheetJob && selected);
        stop->setEnabled(m_indexSheetJob != nullptr);
    });
}

void MainWindow::onAutoThumbnail()
{
    queueSheets(false);
}

void MainWindow::queueSheets(bool force)
{
    if (m_indexSheetJob)
        return;
    m_sheetQueue.clear();
    for (const auto& idx : m_playlistView->selectionModel()->selectedRows())
        if (const auto item = m_playlistModel->itemAt(idx.row()))
            m_sheetQueue.append(item->id);
    if (m_sheetQueue.isEmpty())
        return;
    m_forceNewSheet = force;
    m_sheetTotal = int(m_sheetQueue.size());
    m_sheetFailed = 0;
    generateNextSheet();
}

void MainWindow::generateNextSheet()
{
    while (!m_sheetQueue.isEmpty())
    {
        const auto item = m_db.getMediaById(m_sheetQueue.takeFirst());
        if (!item)
        {
            ++m_sheetFailed;
            continue;
        }
        auto* job = new IndexSheetGenerator(item->filePath, this, !m_forceNewSheet, item->sheetPath);
        m_indexSheetJob = job;
        m_indexSheetMediaId = item->id;
        statusBar()->showMessage(QStringLiteral("장면 시트 처리 중  %1 / %2  ·  %3")
            .arg(m_sheetTotal - m_sheetQueue.size()).arg(m_sheetTotal).arg(item->title));

        connect(job, &QThread::finished, this, [this, job, item] {
            job->wait();
            job->deleteLater();
            if (m_indexSheetJob != job)
                return;
            m_indexSheetJob = nullptr;
            m_indexSheetMediaId = 0;
            const auto current = m_db.getMediaById(item->id);
            const auto publish = [&]() {
                if (!current || current->filePath != item->filePath)
                    return false;
                if (!job->reusedPath().isEmpty())
                    return m_db.updateSheet(item->id, job->reusedPath());
                if (job->jpeg().isEmpty() || job->metadata().isEmpty())
                    return false;
                const auto dir = QStandardPaths::writableLocation(
                    QStandardPaths::AppDataLocation) + "/thumbnails";
                // Alternate two app-owned slots. A partial write cannot damage
                // the currently referenced pair, even when SQL commit fails.
                QString path = QStringLiteral("%1/%2-sheet.jpg").arg(dir).arg(item->id);
                if (sameLocalPath(path, current->sheetPath))
                    path = QStringLiteral("%1/%2-sheet-alt.jpg").arg(dir).arg(item->id);
                QSaveFile image(path);
                QSaveFile timing(path + ".json");
                return QDir().mkpath(dir) && image.open(QIODevice::WriteOnly)
                    && timing.open(QIODevice::WriteOnly)
                    && image.write(job->jpeg()) == job->jpeg().size()
                    && timing.write(job->metadata()) == job->metadata().size()
                    && image.commit() && timing.commit() && m_db.updateSheet(item->id, path);
            };
            if (publish())
                applyThumbnailResult(item->id);
            else
                ++m_sheetFailed;
            generateNextSheet();
        }, Qt::QueuedConnection);
        job->start(QThread::LowPriority);
        return;
    }
    statusBar()->showMessage(QStringLiteral("장면 시트 처리 완료  ·  성공 %1개  ·  실패 %2개")
        .arg(m_sheetTotal - m_sheetFailed).arg(m_sheetFailed), 5000);
    if (m_sheetFailed)
        QMessageBox::warning(this, "장면 시트 처리 실패",
            QStringLiteral("%1개 영상을 처리하지 못했습니다. 영상 경로와 저장 공간을 확인하세요.").arg(m_sheetFailed));
}

void MainWindow::cancelAutoThumbnailJob()
{
    m_sheetQueue.clear();
    if (m_indexSheetJob)
    {
        m_indexSheetJob->requestInterruption();
        m_indexSheetJob = nullptr;
        m_indexSheetMediaId = 0;
        statusBar()->showMessage("시트 생성을 중지했습니다. 완료된 시트는 유지됩니다.", 3500);
    }
}
