#include "MainWindow.h"
#include "IndexSheetGenerator.h"
#include "MpvPlayerWidget.h"

#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QMessageBox>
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
    if (m_screenshotPending)
    {
        statusBar()->showMessage("이미 썸네일 캡처가 진행 중입니다", 2500);
        return;
    }

    if (!m_playingItem.has_value() || !m_mpvWidget->hasFile()
        || !sameLocalPath(m_playingItem->filePath,
                          m_mpvWidget->currentFilePath()))
    {
        QMessageBox::information(this, "선택 없음",
            "먼저 영상을 재생하세요.");
        return;
    }

    // Bind every asynchronous step to the item that is actually playing.
    // Playlist selection can change freely while mpv writes the image.
    const int mediaId = m_playingItem->id;
    const QString videoPath = m_playingItem->filePath;

    const QString thumbDir = QStandardPaths::writableLocation(
        QStandardPaths::AppDataLocation) + "/thumbnails";
    if (!QDir().mkpath(thumbDir))
    {
        QMessageBox::warning(this, "저장 실패",
            "썸네일 저장 폴더를 만들지 못했습니다.");
        return;
    }

    const QString finalPath = QString("%1/%2.jpg")
        .arg(thumbDir)
        .arg(mediaId);
    const QString temporaryPath = QString("%1/%2-capture-%3.jpg")
        .arg(thumbDir)
        .arg(mediaId)
        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));

    if (m_indexSheetMediaId == mediaId)
        cancelAutoThumbnailJob();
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

    pollScreenshotResult(mediaId, videoPath, temporaryPath, finalPath, 0);
}

void MainWindow::pollScreenshotResult(int mediaId,
                                      const QString& expectedVideoPath,
                                      const QString& temporaryPath,
                                      const QString& finalPath,
                                      int attempt)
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
            "재생 파일이 바뀌어 썸네일 캡처를 취소했습니다", 3000);
        return;
    }

    const QImage captured(temporaryPath);
    if (!captured.isNull())
    {
        const bool stored = replaceFileAtomically(temporaryPath, finalPath);
        QFile::remove(temporaryPath);

        if (!stored || !m_db.updateThumbnail(mediaId, finalPath))
        {
            finish();
            QMessageBox::warning(this, "저장 실패",
                "캡처한 썸네일을 안전하게 저장하지 못했습니다.");
            return;
        }

        applyThumbnailResult(mediaId, finalPath);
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
        [this, mediaId, expectedVideoPath, temporaryPath, finalPath, attempt]() {
            pollScreenshotResult(mediaId, expectedVideoPath, temporaryPath,
                                 finalPath, attempt + 1);
        });
}

void MainWindow::applyThumbnailResult(int mediaId, const QString& path)
{
    auto item = m_db.getMediaById(mediaId);
    if (!item.has_value())
        return;

    item->thumbnailPath = path;
    m_playlistModel->updateItem(*item);

    if (m_currentItem.has_value() && m_currentItem->id == mediaId)
    {
        m_currentItem = item;
        updateThumbnailDisplay(path);
    }
    if (m_loadingItem && m_loadingItem->id == mediaId)
    {
        m_loadingItem->thumbnailPath = path;
        m_loadingItem->isIndexSheet = item->isIndexSheet;
    }
    if (m_playingItem.has_value() && m_playingItem->id == mediaId)
    {
        m_playingItem->thumbnailPath = path;
        m_playingItem->isIndexSheet = item->isIndexSheet;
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
    const QString destPath = QString("%1/%2.%3")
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

    if (m_indexSheetMediaId == mediaId)
        cancelAutoThumbnailJob();
    if (!m_db.updateThumbnail(mediaId, storedPath))
    {
        QMessageBox::warning(this, "저장 실패",
            "썸네일 경로를 데이터베이스에 저장하지 못했습니다.");
        return;
    }
    applyThumbnailResult(mediaId, storedPath);
}

void MainWindow::onAutoThumbnail()
{
    if (!m_currentItem || m_indexSheetJob)
        return;
    if (m_screenshotPending)
    {
        statusBar()->showMessage("현재 프레임을 저장한 뒤 다시 시도하세요.", 3000);
        return;
    }

    const auto item = *m_currentItem;
    auto* job = new IndexSheetGenerator(item.filePath, this);
    m_indexSheetJob = job;
    m_indexSheetMediaId = item.id;
    m_autoThumbButton->setEnabled(false);
    statusBar()->showMessage(QStringLiteral("미리보기 12장 생성 중 · %1").arg(item.title));

    connect(job, &QThread::finished, this, [this, job, item] {
        job->wait();
        job->deleteLater();
        if (m_indexSheetJob != job)
            return;
        m_indexSheetJob = nullptr;
        m_indexSheetMediaId = 0;
        m_autoThumbButton->setEnabled(true);  // Parent tab handles selection state.
        statusBar()->clearMessage();

        // Only publish an intact result to the original media entry.
        const auto current = m_db.getMediaById(item.id);
        if (!current || current->filePath != item.filePath)
            return;
        if (job->jpeg().isEmpty())
        {
            QMessageBox::warning(this, "미리보기 생성 실패",
                QStringLiteral("%1 영상에서 장면을 읽지 못했습니다. 파일과 재생 시간을 확인하세요.").arg(item.title));
            return;
        }

        const QString dir = QStandardPaths::writableLocation(
            QStandardPaths::AppDataLocation) + "/thumbnails";
        const QString path = QStringLiteral("%1/%2-sheet.jpg").arg(dir).arg(item.id);
        QSaveFile output(path);
        if (!QDir().mkpath(dir) || !output.open(QIODevice::WriteOnly)
            || output.write(job->jpeg()) != job->jpeg().size() || !output.commit()
            || !m_db.updateThumbnail(item.id, path, true))
        {
            QMessageBox::warning(this, "저장 실패", "미리보기를 저장하지 못했습니다.");
            return;
        }
        applyThumbnailResult(item.id, path);
        statusBar()->showMessage(QStringLiteral("미리보기 저장 완료 · %1").arg(item.title), 3500);
    }, Qt::QueuedConnection);
    job->start(QThread::LowPriority);
}

void MainWindow::cancelAutoThumbnailJob()
{
    if (m_indexSheetJob)
    {
        m_indexSheetJob->requestInterruption();
        m_indexSheetJob = nullptr;
        m_indexSheetMediaId = 0;
        m_autoThumbButton->setEnabled(true);  // Parent tab handles selection state.
        statusBar()->clearMessage();
    }
}
