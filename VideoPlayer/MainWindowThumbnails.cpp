#include "MainWindow.h"
#include "MpvPlayerWidget.h"

#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetrics>
#include <QImage>
#include <QMessageBox>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <array>
#include <cmath>
#include <functional>
#include <utility>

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

// ------------------------------------------------------------
// IndexSheetGenerator
//   Generates a 4×3 contact-sheet thumbnail (a.k.a. "index sheet")
//   for a video — mirroring the Python reference in
//   reference/index_sheet.py.  Output layout:
//
//     ┌─────────────────────────────────────────────────────┐
//     │ <file name>                          (header, 96 px) │
//     │ 해상도: WxH   재생시간: …   파일크기: …   코덱: …    │
//     ├──────┬──────┬──────┬──────┬──────────────────────────┤
//     │  f0  │  f1  │  f2  │  f3  │ ← 4 × 3 grid of frames   │
//     │  f4  │  f5  │  f6  │  f7  │   evenly distributed     │
//     │  f8  │  f9  │  f10 │  f11 │   between 5% and 95%     │
//     └─────────────────────────────────────────────────────┘
//
//   Frames are captured via mpv's `screenshot-to-file` command, so
//   they run through the same decoder + colour pipeline the player
//   already uses.  Capture is asynchronous (seek + screenshot are
//   queued mpv commands that need a moment to flush), so the
//   generator chains itself via QTimer::singleShot until all 12
//   frames are on disk, then composites them with QPainter and
//   saves a single JPEG.
//
//   Lifetime: the generator must outlive its async chain.  Construct
//   via std::make_shared<…> and call start() — the chain captures a
//   shared_ptr to self in every lambda, so the object stays alive
//   until the final QImage::save() completes.  The done callback is
//   invoked exactly once on either success or failure.
// ------------------------------------------------------------
class IndexSheetGenerator final
    : public std::enable_shared_from_this<IndexSheetGenerator>
{
public:
    using DoneCallback = std::function<void(bool success,
                                            bool cancelled,
                                            const QString& outputPath)>;

    IndexSheetGenerator(MpvPlayerWidget* mpv,
                        QString          videoPath,
                        QString          outputPath,
                        DoneCallback     done)
        : m_mpv(mpv)
        , m_videoPath(std::move(videoPath))
        , m_outputPath(std::move(outputPath))
        , m_done(std::move(done))
    {}

    // Kick off the capture chain. Returns immediately. Every delayed step
    // is tied to the mpv QWidget's QObject lifetime and verifies that the
    // same file is still loaded before touching player state.
    void start(double originalPosition)
    {
        if (!isExpectedFile())
        {
            qWarning() << "[IndexSheet] requested file is not the loaded file:"
                       << m_videoPath << "loaded="
                       << (m_mpv ? m_mpv->currentFilePath() : QString{});
            finish(false, false, false);
            return;
        }

        m_duration = m_mpv->duration();
        m_videoW   = m_mpv->videoWidth();
        m_videoH   = m_mpv->videoHeight();
        m_codec    = m_mpv->videoCodec();
        m_fileSize = QFileInfo(m_videoPath).size();

        if (!std::isfinite(m_duration) || m_duration <= 0.0
            || m_videoW <= 0 || m_videoH <= 0)
        {
            qWarning() << "[IndexSheet] missing metadata — duration="
                       << m_duration << " size=" << m_videoW << "x" << m_videoH;
            finish(false, false, false);
            return;
        }

        const QString tempPattern =
            QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation))
                .filePath(QStringLiteral("videoplayer_indexsheet_XXXXXX"));
        m_tempDir = std::make_unique<QTemporaryDir>(tempPattern);
        if (!m_tempDir->isValid())
        {
            qWarning() << "[IndexSheet] failed to create temporary directory:"
                       << m_tempDir->errorString();
            finish(false, false, false);
            return;
        }

        m_originalPosition = originalPosition;
        m_wasPaused        = m_mpv->isPaused();
        m_mpv->setPaused(true);

        captureNext();
    }

    void cancel(bool restorePlayback = true)
    {
        if (m_finished)
            return;
        m_cancelled = true;
        finish(false, true, restorePlayback);
    }

private:
    // ── layout constants — must match reference/index_sheet.py ──
    static constexpr int TARGET_WIDTH = 1920;
    static constexpr int COLS         = 4;
    static constexpr int ROWS         = 3;
    static constexpr int FRAME_COUNT  = COLS * ROWS;     // 12
    static constexpr int HEADER_H     = 96;

    // ── async capture loop ──
    void captureNext()
    {
        if (m_finished || m_cancelled)
            return;
        if (!isExpectedFile())
        {
            finish(false, true, false);
            return;
        }

        if (m_idx >= FRAME_COUNT)
        {
            compose();
            return;
        }

        // Evenly distributed positions inside [5 %, 95 %] of the
        // timeline — same formula as the Python reference, expressed
        // in seconds instead of frame indices.
        const double frac = 0.05 + 0.90 * static_cast<double>(m_idx)
                                       / (FRAME_COUNT - 1);
        const double pos  = m_duration * frac;
        m_timestamps.push_back(pos);

        const QString framePath = m_tempDir->filePath(
            QStringLiteral("frame_%1.png").arg(m_idx, 2, 10, QChar('0')));
        m_framePaths.push_back(framePath);

        m_mpv->seek(pos);
        waitForSeek(pos, framePath, 0);
    }

    void waitForSeek(double target, const QString& framePath, int attempt)
    {
        if (m_finished || m_cancelled)
            return;
        if (!isExpectedFile())
        {
            finish(false, true, false);
            return;
        }

        // mpv property updates are asynchronous. Wait until time-pos reaches
        // the requested frame instead of assuming every decoder finishes in a
        // fixed 350 ms window.
        if (std::abs(m_mpv->position() - target) > 0.75)
        {
            if (attempt >= 30)
            {
                qWarning() << "[IndexSheet] seek timed out at" << target;
                finish(false, false, true);
                return;
            }
            auto self = shared_from_this();
            QTimer::singleShot(100, m_mpv.data(),
                [self, target, framePath, attempt]() {
                    self->waitForSeek(target, framePath, attempt + 1);
                });
            return;
        }

        auto self = shared_from_this();
        QTimer::singleShot(120, m_mpv.data(), [self, framePath]()
        {
            if (self->m_finished || self->m_cancelled)
                return;
            if (!self->isExpectedFile())
            {
                self->finish(false, true, false);
                return;
            }
            if (!self->m_mpv->takeScreenshot(framePath))
            {
                self->finish(false, false, true);
                return;
            }
            self->waitForFrame(framePath, 0);
        });
    }

    void waitForFrame(const QString& framePath, int attempt)
    {
        if (m_finished || m_cancelled)
            return;
        if (!isExpectedFile())
        {
            finish(false, true, false);
            return;
        }

        const QImage frame(framePath);
        if (!frame.isNull())
        {
            ++m_idx;
            captureNext();
            return;
        }

        if (attempt >= 30)
        {
            qWarning() << "[IndexSheet] screenshot timed out:" << framePath;
            finish(false, false, true);
            return;
        }

        auto self = shared_from_this();
        QTimer::singleShot(100, m_mpv.data(), [self, framePath, attempt]()
        {
            self->waitForFrame(framePath, attempt + 1);
        });
    }

    // ── composite the captured frames into the final JPEG ──
    void compose()
    {
        if (m_finished || m_cancelled || !isExpectedFile())
        {
            finish(false, true, false);
            return;
        }

        // Track metadata may have been unavailable when capture started.
        if (m_codec.isEmpty())
            m_codec = m_mpv->videoCodec();

        const int cell_w   = TARGET_WIDTH / COLS;
        const int cell_h   = static_cast<int>(
            static_cast<double>(cell_w) * m_videoH / m_videoW);
        const int canvas_h = HEADER_H + ROWS * cell_h;

        QImage canvas(TARGET_WIDTH, canvas_h, QImage::Format_RGB32);
        canvas.fill(QColor(24, 24, 24));   // BG_COLOR

        QPainter p(&canvas);
        p.setRenderHint(QPainter::TextAntialiasing,      true);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);

        // ── header strip ──
        // "Malgun Gothic" is Windows' default Korean UI font — the
        // same one the Python reference picks first.  Qt falls back
        // automatically if it's missing.
        QFont titleFont(QStringLiteral("Malgun Gothic"));
        titleFont.setPixelSize(26);
        QFont metaFont(QStringLiteral("Malgun Gothic"));
        metaFont.setPixelSize(18);
        QFont stampFont(QStringLiteral("Malgun Gothic"));
        stampFont.setPixelSize(15);

        // PIL anchors text by its top-left corner; QPainter anchors
        // by the baseline.  Add the font's ascent so the visual
        // position matches the Python output pixel-for-pixel.
        const QFontMetrics titleFm(titleFont);
        const QFontMetrics metaFm (metaFont);

        p.setFont(titleFont);
        p.setPen(QColor(240, 240, 240));   // HEADER_FG
        p.drawText(QPointF(16, 10 + titleFm.ascent()),
                   QFileInfo(m_videoPath).fileName());

        p.setFont(metaFont);
        p.setPen(QColor(170, 170, 170));   // META_FG
        const QString resStr = (m_videoW > 0 && m_videoH > 0)
            ? QStringLiteral("%1×%2").arg(m_videoW).arg(m_videoH)
            : QStringLiteral("N/A");
        const QString metaLine =
            QStringLiteral("해상도: %1   재생 시간: %2   파일 크기: %3   코덱: %4")
                .arg(resStr,
                     fmtDuration(m_duration),
                     fmtSize(m_fileSize),
                     m_codec.isEmpty() ? QStringLiteral("N/A") : m_codec);
        p.drawText(QPointF(16, 52 + metaFm.ascent()), metaLine);

        // Separator line at the bottom of the header.
        p.setPen(QColor(55, 55, 55));      // SEPARATOR_FG
        p.drawLine(0, HEADER_H - 1, TARGET_WIDTH, HEADER_H - 1);

        // ── grid of frames ──
        const QFontMetrics stampFm(stampFont);
        for (int i = 0; i < FRAME_COUNT && i < m_framePaths.size(); ++i)
        {
            const int col = i % COLS;
            const int row = i / COLS;
            const int x   = col * cell_w;
            const int y   = HEADER_H + row * cell_h;

            QImage frame(m_framePaths[i]);
            if (frame.isNull())
            {
                p.end();
                qWarning() << "[IndexSheet] captured frame is unreadable:"
                           << m_framePaths[i];
                finish(false, false, true);
                return;
            }

            const QImage scaled = frame.scaled(
                cell_w, cell_h,
                Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            p.drawImage(x, y, scaled);

            // Timestamp overlay — right-bottom anchored, with an
            // 8-direction black outline (matches PIL's _OUTLINE_OFFSETS).
            p.setFont(stampFont);
            const QString ts     = fmtDuration(m_timestamps[i]);
            const int     textW  = stampFm.horizontalAdvance(ts);
            const int     baseX  = x + cell_w - 8 - textW;
            const int     baseY  = y + cell_h - 8 - stampFm.descent();

            p.setPen(Qt::black);
            for (const auto& [dx, dy] : kOutlineOffsets)
                p.drawText(baseX + dx, baseY + dy, ts);

            p.setPen(Qt::white);
            p.drawText(baseX, baseY, ts);
        }

        p.end();

        const bool saved = canvas.save(m_outputPath, "JPEG", 92);
        if (!saved)
            qWarning() << "[IndexSheet] failed to save JPEG to" << m_outputPath;

        finish(saved, false, true);
    }

    bool isExpectedFile() const
    {
        if (!m_mpv || !m_mpv->hasFile())
            return false;

        const QString expected = QDir::cleanPath(
            QFileInfo(m_videoPath).absoluteFilePath());
        const QString actual = QDir::cleanPath(
            QFileInfo(m_mpv->currentFilePath()).absoluteFilePath());
#ifdef Q_OS_WIN
        return expected.compare(actual, Qt::CaseInsensitive) == 0;
#else
        return expected == actual;
#endif
    }

    void finish(bool success, bool cancelled, bool restorePlayback)
    {
        if (m_finished)
            return;
        m_finished = true;

        if (restorePlayback && isExpectedFile())
        {
            m_mpv->seek(m_originalPosition);
            m_mpv->setPaused(m_wasPaused);
        }

        if (m_done)
        {
            auto done = std::move(m_done);
            done(success, cancelled, m_outputPath);
        }
    }

    // ── formatting helpers — mirror reference/index_sheet.py ──
    static QString fmtDuration(double seconds)
    {
        if (seconds < 0.0) seconds = 0.0;
        const int total = static_cast<int>(seconds);
        const int h     = total / 3600;
        const int m     = (total % 3600) / 60;
        const int s     = total % 60;
        const int cs    = static_cast<int>(std::fmod(seconds, 1.0) * 100.0);
        if (h > 0)
        {
            return QStringLiteral("%1:%2:%3.%4")
                .arg(h,  2, 10, QChar('0'))
                .arg(m,  2, 10, QChar('0'))
                .arg(s,  2, 10, QChar('0'))
                .arg(cs, 2, 10, QChar('0'));
        }
        return QStringLiteral("%1:%2.%3")
            .arg(m,  2, 10, QChar('0'))
            .arg(s,  2, 10, QChar('0'))
            .arg(cs, 2, 10, QChar('0'));
    }

    static QString fmtSize(qint64 bytes)
    {
        double v = static_cast<double>(bytes);
        const char* const units[] = { "B", "KB", "MB", "GB" };
        for (const char* unit : units)
        {
            if (v < 1024.0)
                return QString::asprintf("%.1f %s", v, unit);
            v /= 1024.0;
        }
        return QString::asprintf("%.1f TB", v);
    }

    // 8-neighbourhood used to draw a 1-pixel black outline behind
    // the timestamp text.  Same offsets as PIL's reference.
    static constexpr std::array<std::pair<int, int>, 8> kOutlineOffsets = {{
        {-1,-1}, {0,-1}, {1,-1},
        {-1, 0},         {1, 0},
        {-1, 1}, {0, 1}, {1, 1},
    }};

    // ── inputs / outputs ──
    QPointer<MpvPlayerWidget> m_mpv;
    QString          m_videoPath;
    QString          m_outputPath;
    DoneCallback     m_done;

    // ── transient state during capture ──
    std::unique_ptr<QTemporaryDir> m_tempDir;
    QStringList      m_framePaths;
    QList<double>    m_timestamps;
    int              m_idx{0};
    bool             m_cancelled{false};
    bool             m_finished{false};
    bool             m_wasPaused{true};
    double           m_originalPosition{0.0};

    // ── cached metadata (gathered once at start) ──
    int     m_videoW{0};
    int     m_videoH{0};
    double  m_duration{0.0};
    QString m_codec;
    qint64  m_fileSize{0};
};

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
        QMessageBox::information(this, "No Selection",
            "Select and play a video first.");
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
            "먼저 플레이리스트에서 영상을 선택하세요.");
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

    if (!m_db.updateThumbnail(mediaId, storedPath))
    {
        QMessageBox::warning(this, "저장 실패",
            "썸네일 경로를 데이터베이스에 저장하지 못했습니다.");
        return;
    }
    applyThumbnailResult(mediaId, storedPath);
}

// ============================================================
// Slot — auto-generate an index-sheet thumbnail
//
// Mirrors the Python reference (reference/index_sheet.py): 12
// evenly-spaced frames between 5 % and 95 % of the timeline,
// laid out as a 4 × 3 grid with a metadata header strip.  The
// heavy lifting lives in IndexSheetGenerator above; this slot
// just validates state, builds the output path, and kicks the
// generator off.
// ============================================================

void MainWindow::onAutoThumbnail()
{
    if (m_indexSheetJob || m_pendingAutoThumbnailId != 0)
    {
        statusBar()->showMessage("이미 인덱스 시트 생성이 진행 중입니다", 2500);
        return;
    }

    if (!m_currentItem.has_value())
    {
        QMessageBox::information(this, "선택 없음",
            "먼저 플레이리스트에서 영상을 선택하세요.");
        return;
    }

    const int requestedId = m_currentItem->id;
    const int row = m_playlistModel->rowForId(requestedId);
    if (row < 0)
    {
        QMessageBox::warning(this, "생성 실패",
            "선택한 영상을 플레이리스트에서 찾지 못했습니다.");
        return;
    }

    // The generator seeks through the active decoder, so make the requested
    // item the actual playback item first. fileLoaded will wake the pending
    // job once mpv has reliable duration/dimension metadata.
    if (!isLoadedItem(requestedId)
        && (!m_loadingItem || m_loadingItem->id != requestedId))
    {
        playItemAtRow(row);
        if (!m_loadingItem || m_loadingItem->id != requestedId)
            return;
    }

    m_pendingAutoThumbnailId = requestedId;
    m_pendingAutoThumbnailAttempts = 0;
    m_autoThumbButton->setEnabled(false);
    statusBar()->showMessage("인덱스 시트 생성 준비 중…", 0);
    if (!m_loadingItem)
        tryStartPendingAutoThumbnail();
}

void MainWindow::tryStartPendingAutoThumbnail()
{
    if (m_pendingAutoThumbnailId == 0 || m_indexSheetJob)
        return;

    const int mediaId = m_pendingAutoThumbnailId;
    const auto item = m_db.getMediaById(mediaId);
    if (!item.has_value())
    {
        m_pendingAutoThumbnailId = 0;
        m_autoThumbButton->setEnabled(true);
        statusBar()->clearMessage();
        QMessageBox::warning(this, "생성 실패",
            "선택한 영상 정보를 다시 불러오지 못했습니다.");
        return;
    }

    const bool expectedLoaded = isLoadedItem(mediaId);
    const bool metadataReady =
        std::isfinite(m_mpvWidget->duration())
        && m_mpvWidget->duration() > 0.0
        && m_mpvWidget->videoWidth() > 0
        && m_mpvWidget->videoHeight() > 0;

    if (!expectedLoaded || !metadataReady)
    {
        if (++m_pendingAutoThumbnailAttempts <= 50)
        {
            m_autoThumbnailTimer->start(200);
            return;
        }

        m_pendingAutoThumbnailId = 0;
        m_pendingAutoThumbnailAttempts = 0;
        m_autoThumbButton->setEnabled(true);
        statusBar()->clearMessage();
        QMessageBox::warning(this, "생성 실패",
            "영상 로딩 시간이 초과되어 인덱스 시트를 만들지 못했습니다.");
        return;
    }

    const QString thumbDir = QStandardPaths::writableLocation(
        QStandardPaths::AppDataLocation) + "/thumbnails";
    if (!QDir().mkpath(thumbDir))
    {
        m_pendingAutoThumbnailId = 0;
        m_autoThumbButton->setEnabled(true);
        statusBar()->clearMessage();
        QMessageBox::warning(this, "생성 실패",
            "썸네일 저장 폴더를 만들지 못했습니다.");
        return;
    }

    const QString finalPath = QString("%1/%2.jpg")
        .arg(thumbDir)
        .arg(mediaId);
    const QString temporaryPath = QString("%1/%2-index-%3.jpg")
        .arg(thumbDir)
        .arg(mediaId)
        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));

    m_pendingAutoThumbnailId = 0;
    m_pendingAutoThumbnailAttempts = 0;
    statusBar()->showMessage("인덱스 시트 생성 중…", 0);

    const QString videoPath = item->filePath;
    const QPointer<MainWindow> guard(this);
    auto job = std::make_shared<IndexSheetGenerator>(
        m_mpvWidget,
        videoPath,
        temporaryPath,
        [guard, mediaId, finalPath](bool ok,
                                    bool cancelled,
                                    const QString& outPath)
        {
            if (!guard)
            {
                QFile::remove(outPath);
                return;
            }

            guard->m_indexSheetJob.reset();
            guard->m_autoThumbButton->setEnabled(true);
            guard->statusBar()->clearMessage();

            if (cancelled)
            {
                QFile::remove(outPath);
                guard->statusBar()->showMessage(
                    "재생 파일이 바뀌어 인덱스 시트 생성을 취소했습니다", 3000);
                return;
            }

            if (!ok)
            {
                QFile::remove(outPath);
                QMessageBox::warning(guard, "생성 실패",
                    "인덱스 시트 생성에 실패했습니다.\n"
                    "로그 파일을 확인하세요.");
                return;
            }

            const bool stored = replaceFileAtomically(outPath, finalPath);
            QFile::remove(outPath);
            if (!stored || !guard->m_db.updateThumbnail(mediaId, finalPath, true))
            {
                QMessageBox::warning(guard, "저장 실패",
                    "완성된 인덱스 시트를 안전하게 저장하지 못했습니다.");
                return;
            }

            guard->applyThumbnailResult(mediaId, finalPath);
            guard->statusBar()->showMessage("인덱스 시트를 저장했습니다", 2500);
            qDebug() << "[IndexSheet] saved" << finalPath;
        });
    // The capture borrows the main decoder. Keep this position across a
    // cancellation too: seek() returns before the cached time-pos changes.
    const CapturePosition original{mediaId, viewingPosition()};
    m_indexSheetJob = job;
    job->start(original.seconds);
    if (m_indexSheetJob == job)  // setup may have failed before any seek
        m_capturePosition = original;
}

void MainWindow::cancelAutoThumbnailJob(bool restorePlayback)
{
    m_autoThumbnailTimer->stop();
    if (m_pendingAutoThumbnailId)
        statusBar()->clearMessage();
    m_pendingAutoThumbnailId = 0;
    m_pendingAutoThumbnailAttempts = 0;

    if (m_indexSheetJob)
    {
        const auto job = m_indexSheetJob;
        job->cancel(restorePlayback);
    }
    else if (m_autoThumbButton)
        m_autoThumbButton->setEnabled(true);
}
