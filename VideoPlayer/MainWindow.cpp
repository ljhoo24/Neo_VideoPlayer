#include "MainWindow.h"

#include "MpvPlayerWidget.h"
#include "OptionsDialog.h"
#include "IconFont.h"
#include "ThemeManager.h"

#include <QApplication>
#include <QStyleHints>
#include <QSplitter>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QListView>
#include <QLineEdit>
#include <QPushButton>
#include <QLabel>
#include <QSpinBox>
#include <QAbstractSpinBox>
#include <QTextEdit>
#include <QSlider>
#include <QComboBox>
#include <QGroupBox>
#include <QTabWidget>
#include <QListWidget>
#include <QInputDialog>
#include <QFrame>
#include <QFileDialog>
#include <QFileInfo>
#include <QStandardPaths>
#include <QDir>
#include <QDirIterator>
#include <QPixmap>
#include <QTimer>
#include <QMessageBox>
#include <QSizePolicy>
#include <QEvent>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QCursor>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QUrl>
#include <QScrollArea>
#include <QScrollBar>
#include <QFile>
#include <QStatusBar>
#include <QSqlDatabase>
#include <QAction>
#include <QActionGroup>
#include <QMenuBar>
#include <QMenu>
#include <QWidgetAction>
#include <QKeySequence>
#include <QSettings>
#include <QScreen>
#include <QSet>
#include <QSignalBlocker>
#include <QScopedValueRollback>
#include <QProxyStyle>
#include <QStyledItemDelegate>
#include <QStyleOptionViewItem>
#include <QStyleOptionSlider>
#include <QResizeEvent>
#include <QCloseEvent>
#include <QDialog>
#include <QKeyEvent>
#include <QEventLoop>
#include <QDebug>
#include <QPainter>
#include <QImage>
#include <QFont>
#include <QFontMetrics>
#include <QPointF>
#include <QPointer>
#include <QTemporaryDir>
#include <QSaveFile>
#include <QUuid>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <utility>

// ============================================================
// File-scope helpers
// ============================================================

static bool sameLocalPath(const QString& lhs, const QString& rhs)
{
    if (lhs.isEmpty() || rhs.isEmpty())
        return false;

    const QString left = QDir::cleanPath(QFileInfo(lhs).absoluteFilePath());
    const QString right = QDir::cleanPath(QFileInfo(rhs).absoluteFilePath());
#ifdef Q_OS_WIN
    return left.compare(right, Qt::CaseInsensitive) == 0;
#else
    return left == right;
#endif
}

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
// AbsoluteSliderStyle
//   QSlider's default behaviour for a left-click on the groove is
//   "add/subtract one pageStep", not "jump to the clicked position".
//   Flipping SH_Slider_AbsoluteSetButtons to include Qt::LeftButton
//   makes left-click teleport the handle to the click position —
//   exactly the "click the bar to seek here" behaviour the user asked
//   for.  Applied to m_seekSlider only.
//
//   Note: the hint name changed in Qt 6 from the old
//   SH_Slider_AbsoluteSetButtonControl (singular) to
//   SH_Slider_AbsoluteSetButtons (plural) — the latter is what Qt
//   6.8.3 ships.
// ------------------------------------------------------------
class AbsoluteSliderStyle final : public QProxyStyle
{
public:
    using QProxyStyle::QProxyStyle;

    int styleHint(QStyle::StyleHint      hint,
                  const QStyleOption*    opt,
                  const QWidget*         w,
                  QStyleHintReturn*      ret) const override
    {
        if (hint == QStyle::SH_Slider_AbsoluteSetButtons)
            return Qt::LeftButton;
        return QProxyStyle::styleHint(hint, opt, w, ret);
    }
};

// ------------------------------------------------------------
// PlaylistItemDelegate
//   Leaves Qt's native list/grid rendering intact, then adds a slim
//   playback-progress rail at the bottom of the active item. The model
//   still exposes the percentage as text and a role for accessibility;
//   this visual layer makes progress scannable at a glance.
// ------------------------------------------------------------
class PlaylistItemDelegate final : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter* painter,
               const QStyleOptionViewItem& option,
               const QModelIndex& index) const override
    {
        QStyledItemDelegate::paint(painter, option, index);

        const bool playing = index.data(
            static_cast<int>(PlaylistModel::MediaRole::IsPlaying)).toBool();
        const int progress = index.data(
            static_cast<int>(PlaylistModel::MediaRole::PlaybackProgress)).toInt();
        if (!playing || progress < 0)
            return;

        QRectF track(option.rect.adjusted(10, 0, -10, -4));
        track.setTop(track.bottom() - 3.0);
        if (track.width() <= 0.0)
            return;

        const bool selected = option.state.testFlag(QStyle::State_Selected);
        QColor fill = option.palette.color(
            selected ? QPalette::HighlightedText : QPalette::Highlight);
        QColor rail = fill;
        rail.setAlpha(55);

        painter->save();
        painter->setClipRect(option.rect);
        painter->setRenderHint(QPainter::Antialiasing, true);
        painter->setPen(Qt::NoPen);
        painter->setBrush(rail);
        painter->drawRoundedRect(track, 2.0, 2.0);

        QRectF completed = track;
        completed.setWidth(track.width() * qBound(0, progress, 100) / 100.0);
        if (completed.width() > 0.0)
        {
            painter->setBrush(fill);
            painter->drawRoundedRect(completed, 2.0, 2.0);
        }
        painter->restore();
    }
};

// ------------------------------------------------------------
// ThumbnailLabel
//   Thin QLabel subclass that keeps the "source" pixmap (the one
//   loaded from disk, at native resolution) and re-scales it on every
//   resize.  Without this, setPixmap(px.scaled(size(), …)) is a
//   one-shot — later resizes leave a too-small or cropped image.
//
//   Intentionally NO Q_OBJECT — no new signals/slots/properties, so
//   we don't need a MOC pass on MainWindow.cpp.
// ------------------------------------------------------------
class ThumbnailLabel final : public QLabel
{
public:
    using QLabel::QLabel;

    void setSourcePixmap(const QPixmap& p)
    {
        m_source = p;
        rescale();
    }

    void clearSource()
    {
        m_source = QPixmap();
        QLabel::setPixmap({});
    }

    [[nodiscard]] bool hasSource() const noexcept
    {
        return !m_source.isNull();
    }

protected:
    void resizeEvent(QResizeEvent* e) override
    {
        QLabel::resizeEvent(e);
        rescale();
    }

private:
    void rescale()
    {
        if (m_source.isNull() || size().isEmpty())
            return;
        QLabel::setPixmap(m_source.scaled(
            size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }

    QPixmap m_source;
};

// ------------------------------------------------------------
// ImageViewerDialog
//   Simple borderless-ish top-level window that shows a pixmap at the
//   largest size the window can accommodate.  Behaviour:
//     - starts large (1200×800), the user can resize freely
//     - image is rescaled on every resize with upscaling allowed, so
//       small source images fill the window
//     - mouse wheel zooms in / out — anchored on the cursor position,
//       so the pixel under the mouse stays under the mouse during the
//       zoom (huge UX win over the naive center-zoom)
//     - left-button drag pans the image while zoomed in (image larger
//       than viewport). Cursor switches to OpenHand on hover and
//       ClosedHand while dragging.
//     - Esc closes (QDialog default handles it via keyPressEvent)
//     - Qt::Window flag gives full min/max/close window chrome on
//       Windows — otherwise QDialog only gets a plain close button
//   No Q_OBJECT needed (no new signals/slots).
// ------------------------------------------------------------
class ImageViewerDialog final : public QDialog
{
public:
    ImageViewerDialog(const QPixmap& pixmap,
                      const QString& title,
                      QWidget*       parent = nullptr)
        : QDialog(parent), m_source(pixmap)
    {
        setWindowTitle(title.isEmpty() ? QStringLiteral("이미지 미리보기") : title);
        setWindowFlags(Qt::Window
                       | Qt::WindowTitleHint
                       | Qt::WindowSystemMenuHint
                       | Qt::WindowMinMaxButtonsHint
                       | Qt::WindowCloseButtonHint);
        resize(1200, 800);
        setMinimumSize(320, 240);

        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);

        m_scrollArea = new QScrollArea(this);
        m_scrollArea->setAlignment(Qt::AlignCenter);
        m_scrollArea->setStyleSheet("QScrollArea { background:#000; border:none; }");
        m_scrollArea->viewport()->setStyleSheet("background:#000;");
        m_scrollArea->setWidgetResizable(false);

        m_label = new QLabel(this);
        m_label->setAlignment(Qt::AlignCenter);
        m_label->setStyleSheet("background:#000;");
        m_scrollArea->setWidget(m_label);

        layout->addWidget(m_scrollArea);

        // Intercept wheel + mouse events on the viewport so we can
        // (a) zoom anchored at the cursor, (b) pan on left-drag, and
        // (c) update the cursor shape to advertise pan availability.
        m_scrollArea->viewport()->installEventFilter(this);
        m_scrollArea->viewport()->setMouseTracking(true);
    }

protected:
    bool eventFilter(QObject* obj, QEvent* e) override
    {
        if (obj != m_scrollArea->viewport())
            return QDialog::eventFilter(obj, e);

        switch (e->type())
        {
        case QEvent::Wheel:
        {
            auto* we = static_cast<QWheelEvent*>(e);
            // Anchor zoom on the cursor position inside the viewport.
            // position() is in viewport coordinates already (Qt6).
            applyZoomAt(we->angleDelta().y() > 0 ? 1.15 : 1.0 / 1.15,
                        we->position().toPoint());
            return true;
        }

        case QEvent::MouseButtonPress:
        {
            auto* me = static_cast<QMouseEvent*>(e);
            if (me->button() == Qt::LeftButton && canPan())
            {
                m_panning      = true;
                m_panStart     = me->pos();
                m_scrollHStart = m_scrollArea->horizontalScrollBar()->value();
                m_scrollVStart = m_scrollArea->verticalScrollBar()->value();
                m_scrollArea->viewport()->setCursor(Qt::ClosedHandCursor);
                return true;
            }
            break;
        }

        case QEvent::MouseMove:
        {
            auto* me = static_cast<QMouseEvent*>(e);
            if (m_panning)
            {
                // Translate the scroll bars by the inverse of the
                // pointer delta — the image "follows the finger".
                // Using setValue (not setSliderPosition) so the change
                // is immediate, no animation/snapping latency.
                const QPoint d = me->pos() - m_panStart;
                m_scrollArea->horizontalScrollBar()
                    ->setValue(m_scrollHStart - d.x());
                m_scrollArea->verticalScrollBar()
                    ->setValue(m_scrollVStart - d.y());
                return true;
            }
            // Not dragging — just keep the cursor shape honest as the
            // mouse glides over zoomed-in vs zoomed-out areas.
            updatePanCursor();
            break;
        }

        case QEvent::MouseButtonRelease:
        {
            auto* me = static_cast<QMouseEvent*>(e);
            if (m_panning && me->button() == Qt::LeftButton)
            {
                m_panning = false;
                updatePanCursor();
                return true;
            }
            break;
        }

        case QEvent::Enter:
        case QEvent::Leave:
            updatePanCursor();
            break;

        default:
            break;
        }

        return QDialog::eventFilter(obj, e);
    }

    void resizeEvent(QResizeEvent* e) override
    {
        QDialog::resizeEvent(e);
        updateDisplay();
    }

    void showEvent(QShowEvent* e) override
    {
        QDialog::showEvent(e);
        updateDisplay();
    }

private:
    // True when the image is currently larger than the viewport, i.e.
    // there's somewhere to pan to. Auto-fit (m_zoomFactor < 0) never
    // qualifies because the image is shrunk to fit by definition.
    bool canPan() const
    {
        if (m_zoomFactor < 0.0) return false;
        const QSize vp = m_scrollArea->viewport()->size();
        const QSize ls = m_label->size();
        return ls.width() > vp.width() || ls.height() > vp.height();
    }

    void updatePanCursor()
    {
        if (m_panning) return;   // ClosedHand is owned by the drag
        m_scrollArea->viewport()->setCursor(
            canPan() ? Qt::OpenHandCursor : Qt::ArrowCursor);
    }

    // Zoom by `factor` while keeping the image pixel under
    // `viewportAnchor` glued under the cursor. Equivalent to:
    //   1. record where the cursor maps to in image space pre-zoom
    //   2. apply the zoom (rescale + relayout the label)
    //   3. shift the scroll bars so the same image-space point lands
    //      back at viewportAnchor.
    void applyZoomAt(qreal factor, QPoint viewportAnchor)
    {
        if (m_source.isNull()) return;

        // Promote auto-fit to an explicit factor on first zoom so the
        // anchor math below has a real baseline.
        if (m_zoomFactor < 0.0)
        {
            const QSize vp = m_scrollArea->viewport()->size();
            const qreal fw = qreal(vp.width())  / m_source.width();
            const qreal fh = qreal(vp.height()) / m_source.height();
            m_zoomFactor   = qMin(fw, fh);
        }

        // Convert anchor (viewport coords) → label coords → image
        // pixel coords pre-zoom. mapFrom handles the case where the
        // label is centred (smaller than viewport, large negative or
        // positive offset).
        const QPoint anchorInLabel =
            m_label->mapFrom(m_scrollArea->viewport(), viewportAnchor);

        QPointF imgPx{0.0, 0.0};
        if (m_label->width() > 0 && m_label->height() > 0)
        {
            imgPx.setX(qreal(anchorInLabel.x()) * m_source.width()
                                                / qreal(m_label->width()));
            imgPx.setY(qreal(anchorInLabel.y()) * m_source.height()
                                                / qreal(m_label->height()));
        }

        const qreal newZoom = qBound(0.05, m_zoomFactor * factor, 20.0);
        if (qFuzzyCompare(newZoom, m_zoomFactor))
            return;   // clamped — nothing to do, don't disturb scroll
        m_zoomFactor = newZoom;
        updateDisplay();

        // After rescale, where does that same image pixel sit inside
        // the *new* label?
        const QPoint newAnchorInLabel{
            qRound(imgPx.x() * m_zoomFactor),
            qRound(imgPx.y() * m_zoomFactor),
        };

        // We want newAnchorInLabel, when mapped to viewport, to equal
        // viewportAnchor. Adjust scrollbars by the difference between
        // current and desired viewport position of that label point.
        const QPoint curViewportPos =
            m_scrollArea->viewport()->mapFrom(m_label, newAnchorInLabel);
        const QPoint shift = curViewportPos - viewportAnchor;

        auto* hbar = m_scrollArea->horizontalScrollBar();
        auto* vbar = m_scrollArea->verticalScrollBar();
        hbar->setValue(hbar->value() + shift.x());
        vbar->setValue(vbar->value() + shift.y());

        updatePanCursor();
    }

    void updateDisplay()
    {
        if (m_source.isNull()) return;
        QSize sz;
        if (m_zoomFactor < 0.0) {
            // Auto-fit: scale to viewport while keeping aspect ratio.
            sz = m_source.size().scaled(
                m_scrollArea->viewport()->size(), Qt::KeepAspectRatio);
        } else {
            sz = QSize(qRound(m_source.width()  * m_zoomFactor),
                       qRound(m_source.height() * m_zoomFactor));
        }
        QPixmap scaled = m_source.scaled(sz, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        m_label->setPixmap(scaled);
        m_label->resize(scaled.size());

        updatePanCursor();
    }

    QPixmap      m_source;
    QScrollArea* m_scrollArea{nullptr};
    QLabel*      m_label{nullptr};
    qreal        m_zoomFactor{-1.0};   // negative = auto-fit

    // Pan-drag state
    bool         m_panning{false};
    QPoint       m_panStart;            // viewport coord of LMB-down
    int          m_scrollHStart{0};     // scrollbar snapshot at drag start
    int          m_scrollVStart{0};
};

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

// ------------------------------------------------------------
// Video file extension helpers
//   Single source of truth for the "is this a video?" question —
//   shared between the QFileDialog filter string and the recursive
//   folder scanner's QDirIterator name filters.  Extending playback
//   support later = add an extension here and nowhere else.
// ------------------------------------------------------------
static const QStringList& videoExtensions()
{
    static const QStringList exts = {
        "mp4", "mkv", "avi", "mov", "wmv", "flv", "webm",
        "m4v", "ts",  "m2ts","mpg", "mpeg","3gp", "ogv"
    };
    return exts;
}

// Name filters in QDir glob form: "*.mp4", "*.mkv", ...
// QDirIterator matches these case-insensitively on Windows, so
// "Foo.MP4" will match "*.mp4".
static QStringList videoNameFilters()
{
    QStringList out;
    out.reserve(videoExtensions().size());
    for (const QString& e : videoExtensions())
        out << (QStringLiteral("*.") + e);
    return out;
}

// Expand a drag-and-drop payload into the list of video files it names,
// in drop order. Folders are walked recursively (same filters as the
// "폴더 추가" scan); non-local URLs and non-video files are ignored.
static QStringList collectDroppedVideos(const QMimeData* mime)
{
    QStringList out;
    if (!mime || !mime->hasUrls())
        return out;

    const QSet<QString> videoExts =
        QSet<QString>(videoExtensions().begin(), videoExtensions().end());

    for (const QUrl& url : mime->urls())
    {
        if (!url.isLocalFile()) continue;
        const QString path = url.toLocalFile();
        const QFileInfo fi(path);

        if (fi.isDir())
        {
            QDirIterator it(path,
                            videoNameFilters(),
                            QDir::Files | QDir::Readable,
                            QDirIterator::Subdirectories
                              | QDirIterator::FollowSymlinks);
            while (it.hasNext())
                out << it.next();
        }
        else if (videoExts.contains(fi.suffix().toLower()))
        {
            out << path;
        }
    }
    return out;
}

// Status-bar text for a drop: how many files were new vs. already in the
// library (and therefore only moved to the top).
static QString dropSummary(int added, int bumped)
{
    if (added > 0 && bumped > 0)
        return QString("%1개 파일 추가됨 · 기존 %2개 맨 위로 이동").arg(added).arg(bumped);
    if (added > 0)
        return QString("%1개 파일 추가됨").arg(added);
    return QString("기존 %1개 맨 위로 이동").arg(bumped);
}

// Assembled filter string for QFileDialog.  Kept as a helper so the
// dialog filter and the recursive scan always agree on the extension
// list.
static QString videoFileDialogFilter()
{
    QStringList globs;
    globs.reserve(videoExtensions().size());
    for (const QString& e : videoExtensions())
        globs << (QStringLiteral("*.") + e);

    return QStringLiteral("Video Files (") + globs.join(QChar(' '))
         + QStringLiteral(");;All Files (*)");
}

// Return the first existing "<videoBase>_index.<ext>" sibling of
// videoPath, or an empty string if none is found.
//
//   Input:   C:/foo/bar/iam.mp4
//   Looks for:
//     C:/foo/bar/iam_index.jpg   (preferred — the ".jpg" hint the
//                                   user explicitly mentioned)
//     C:/foo/bar/iam_index.jpeg
//     C:/foo/bar/iam_index.png
//     C:/foo/bar/iam_index.bmp
//     C:/foo/bar/iam_index.webp
//
// "completeBaseName" handles multi-dot filenames correctly
// (e.g. "movie.2023.1080p.mkv" → "movie.2023.1080p").
static QString findIndexSheetFor(const QString& videoPath)
{
    const QFileInfo fi(videoPath);
    const QString base =
        fi.absolutePath() + QLatin1Char('/') +
        fi.completeBaseName() + QStringLiteral("_index");

    static constexpr const char* kExts[] =
        { ".jpg", ".jpeg", ".png", ".bmp", ".webp" };

    for (const char* ext : kExts)
    {
        const QString candidate = base + QLatin1String(ext);
        if (QFileInfo::exists(candidate))
            return candidate;
    }
    return {};
}

// ----------------------------------------
// Playback-speed steps
//   Single source of truth shared between the speed combo (index →
//   value) and the +/- shortcuts (step through the list). Index 2 ==
//   1.0× is the neutral default.
// ----------------------------------------
static constexpr std::array<double, 7> kSpeedSteps = {
    0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0
};
static constexpr int kSpeedDefaultIndex = 2;   // 1.0×

// Nearest speed-step index for an arbitrary speed value (used when
// restoring a persisted speed that may not land exactly on a step).
static int nearestSpeedIndex(double speed)
{
    int    best     = kSpeedDefaultIndex;
    double bestDist = 1e9;
    for (int i = 0; i < static_cast<int>(kSpeedSteps.size()); ++i)
    {
        const double d = std::abs(kSpeedSteps[i] - speed);
        if (d < bestDist) { bestDist = d; best = i; }
    }
    return best;
}

// ============================================================
// Constructor
// ============================================================

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
{
    setWindowTitle("VideoPlayer");
    setFocusPolicy(Qt::StrongFocus);
    setMinimumSize(980, 620);
    resize(1280, 720);

    // Load the playlist view mode before setupUI() — buildLeftPanel()
    // reads m_playlistGridMode to configure the QListView on creation.
    // Stored as "list"/"grid" text; default is the classic list.
    m_playlistGridMode =
        (QSettings().value("ui/playlistView", "list").toString() == "grid");

    // Side panel (library) collapse state + placement — read before
    // setupUI() so the splitter is built in the right order from the start.
    {
        QSettings s;
        m_sidePanelVisible = s.value("ui/sidePanelVisible", true).toBool();
        m_sidePanelOnRight =
            (s.value("ui/sidePanelPosition", "left").toString() == "right");
    }

    setupDatabase();
    setupUI();          // UI first — m_mpvWidget must exist before createActions
    createActions();    // build QActions (and default shortcuts)
    loadShortcuts();    // override defaults with any persisted values
    setupMenuBar();     // populate menu bar with the actions
    setupConnections();
    updateSidePanelButton();   // tooltip needs the (possibly customised) shortcut

    // Keep the window itself as the neutral shortcut focus target. Without
    // this, QLineEdit (the first focusable child) becomes the implicit focus
    // widget and consumes Left/Right after returning with Alt+Tab.
    setFocus(Qt::OtherFocusReason);

    // Mouse-wheel events are routed by cursor position in eventFilter().
    // Install the filter application-wide so we see the wheel no matter
    // which widget Windows delivered it to: WM_MOUSEWHEEL targets the
    // *focused* window, and mpv's WS_DISABLED render HWND keeps focus off
    // the playlist, so a hovered list would never scroll otherwise. The
    // fullscreen OSD auto-show/hide (MouseMove) handler rides on this too.
    qApp->installEventFilter(this);

    // Restore persisted filter values BEFORE the initial playlist load.
    // Writing into the widgets fires the textChanged / valueChanged
    // signals we just connected, which propagates the values into the
    // PlaylistModel — so when refreshPlaylist() runs immediately below,
    // loadFromDatabase() + applyFilter() produce the already-filtered
    // view in one shot, instead of flashing the unfiltered list first.
    {
        QSettings s;
        const QString savedSearch = s.value("filter/searchText").toString();
        const int     savedMinRat = s.value("filter/minRating", 0).toInt();
        if (!savedSearch.isEmpty())
            m_searchEdit->setText(savedSearch);
        if (savedMinRat > 0)
            m_minRatingSpinBox->setValue(savedMinRat);

        // One-shot migration from the old boolean checkbox setting to
        // the new 3-state combo. Runs only when the new key is absent
        // *and* the old key exists — i.e. the very first launch after
        // this version is installed. Old true → Standard, old false →
        // Off. We then drop the old key so subsequent launches go
        // straight through the new code path.
        if (!s.contains("playback/upscaleMode")
            && s.contains("playback/upscaleEnabled"))
        {
            const int migrated =
                s.value("playback/upscaleEnabled").toBool() ? 1 : 0;
            s.setValue("playback/upscaleMode", migrated);
            s.remove("playback/upscaleEnabled");
            qInfo() << "[settings] migrated upscaleEnabled →"
                    << "upscaleMode =" << migrated;
        }

        // Apply saved NIS sharpness BEFORE restoring the upscale mode
        // — otherwise setCurrentIndex(NIS) triggers
        // applyUpscalingProfile with the default sharpness, then we'd
        // overwrite it a moment later. Doing sharpness first means the
        // shader is patched correctly on its first compile.
        const double savedSharp =
            s.value("playback/nisSharpness", 0.5).toDouble();
        m_mpvWidget->setNisSharpness(savedSharp);

        // "이어보기" option — default enabled.
        m_resumeEnabled =
            s.value("playback/resumeEnabled", true).toBool();

        // 항상 위 — restore the persisted always-on-top preference. Applied
        // below (after the window is fully built) via onToggleAlwaysOnTop so
        // the window flag + checkable action come up consistent.
        m_alwaysOnTop = s.value("ui/alwaysOnTop", false).toBool();

        // 오디오 — restore the processing knobs and push them into the
        // mpv widget. "af" is a global mpv property so applying once here
        // (after m_mpvWidget exists) is enough; it persists across files.
        m_mpvWidget->setBassGain(s.value("audio/bass", 0).toInt());
        m_mpvWidget->setTrebleGain(s.value("audio/treble", 0).toInt());
        m_mpvWidget->setPreampGain(s.value("audio/preamp", 0).toInt());
        m_mpvWidget->setAudioNormalize(
            s.value("audio/normalize", false).toBool());

        // Restore the upscale mode. setCurrentIndex fires
        // currentIndexChanged, which is wired to setUpscaleMode +
        // QSettings persistence — so the mpv side picks up the value
        // without an explicit call here. Index 0 is the default; only
        // bother re-setting when stored value differs, to avoid an
        // extra no-op signal during startup.
        const int savedMode =
            s.value("playback/upscaleMode", 0).toInt();
        if (savedMode > 0 && savedMode < m_upscaleCombo->count())
            m_upscaleCombo->setCurrentIndex(savedMode);

        // Restore playback speed. Snap the stored value to the nearest
        // combo step; setCurrentIndex fires onSpeedChanged which applies
        // it to mpv. Only re-set when it differs from the 1.0× default to
        // avoid a redundant no-op signal at startup.
        const double savedSpeed =
            s.value("playback/speed", 1.0).toDouble();
        const int    speedIdx = nearestSpeedIndex(savedSpeed);
        if (speedIdx != kSpeedDefaultIndex)
            m_speedCombo->setCurrentIndex(speedIdx);
        else
            m_mpvWidget->setSpeed(kSpeedSteps[kSpeedDefaultIndex]);
    }

    refreshPlaylist();

    // Restore the last-played entry as the current selection (no auto-
    // play — just put the cursor where the user left off so a single
    // Enter / space resumes from a familiar starting point). Saved id
    // may not be present in the current filtered view (entry deleted or
    // hidden by a saved filter); in that case we silently skip.
    {
        const int savedId =
            QSettings().value("playback/lastPlayedId", -1).toInt();
        if (savedId > 0)
        {
            const int row = m_playlistModel->rowForId(savedId);
            if (row >= 0)
            {
                const QModelIndex idx = m_playlistModel->index(row);
                m_playlistView->setCurrentIndex(idx);
                m_playlistView->scrollTo(idx,
                    QAbstractItemView::PositionAtCenter);
                // currentChanged → onPlaylistItemSelected fires from
                // setCurrentIndex above and populates m_currentItem +
                // rating/memo/thumbnail, so no extra work needed here.
            }
        }
    }

    m_fsHideTimer = new QTimer(this);
    m_fsHideTimer->setSingleShot(true);
    m_fsHideTimer->setInterval(2500);   // hide a couple seconds after the mouse settles
    connect(m_fsHideTimer, &QTimer::timeout, this, [this] {
        // Title OSD and controls overlay share one auto-hide lifecycle —
        // hide them together.
        if (isFullScreen())
        {
            m_controlsBar->hide();
            if (m_fsTitleLabel) m_fsTitleLabel->hide();
        }
    });

    // Apply the persisted "항상 위" preference once the window is on-screen.
    // Deferred to the event loop because setWindowFlag()+show() only takes
    // effect on a real native window — main() shows us right after construction.
    if (m_alwaysOnTop)
    {
        m_actAlwaysOnTop->setChecked(true);
        QTimer::singleShot(0, this, [this] { onToggleAlwaysOnTop(true); });
    }
}

// ============================================================
// Database initialisation
// ============================================================

void MainWindow::setupDatabase()
{
    // Check the SQL plugin is loadable before attempting to open a connection
    if (!QSqlDatabase::isDriverAvailable("QSQLITE"))
    {
        const QString msg =
            "QSQLITE driver not found.\n\n"
            "Make sure sqldrivers\\qsqlite.dll exists next to the executable.\n"
            "The playlist will not work until this is resolved.";

        qWarning() << "[DB] QSQLITE driver unavailable";
        QTimer::singleShot(0, this, [this, msg]()
        {
            QMessageBox::critical(this, "Database Error", msg);
        });
        statusBar()->showMessage("DB: QSQLITE 드라이버 없음", 0);
        return;
    }

    const QString appData = QStandardPaths::writableLocation(
        QStandardPaths::AppDataLocation);

    if (!QDir().mkpath(appData))
        qWarning() << "[DB] mkpath failed for:" << appData;

    const QString dbPath = appData + "/videoplayer.db";
    qDebug() << "[DB] opening:" << dbPath;

    if (!m_db.initialize(dbPath))
    {
        const QString logPath = appData + "/app.log";

        // Defer the dialog until after the event loop starts so the main window
        // is fully visible when the error pops up.
        QTimer::singleShot(0, this, [this, dbPath, logPath]()
        {
            QMessageBox::critical(this, "Database Error",
                "SQLite 데이터베이스를 열지 못했습니다.\n\n"
                "경로: " + dbPath + "\n\n"
                "로그 파일을 확인하세요:\n" + logPath);
        });

        statusBar()->showMessage("DB 초기화 실패 — 로그 파일 확인 필요", 0);
        return;
    }

    qDebug() << "[DB] initialised OK:" << dbPath;
    statusBar()->showMessage("DB: " + dbPath, 5000);
}

// ============================================================
// UI construction
// ============================================================

void MainWindow::setupUI()
{
    auto* central = new QWidget(this);
    setCentralWidget(central);

    auto* root = new QHBoxLayout(central);
    root->setContentsMargins(4, 4, 4, 4);
    root->setSpacing(4);

    auto* splitter = new QSplitter(Qt::Horizontal, central);
    m_mainSplitter = splitter;
    m_leftPanel = buildLeftPanel();
    splitter->addWidget(m_leftPanel);

    // Player container = [edge strip | player] (strip side follows the panel).
    // The strip is a full-height arrow handle on the edge facing the side
    // panel. It lives OUTSIDE the panel so it stays reachable while the
    // panel is collapsed (it then sits at the window edge), and outside the
    // mpv widget so the native video HWND can't paint over it.
    m_playerContainer = new QWidget(splitter);
    auto* playerRow = new QHBoxLayout(m_playerContainer);
    playerRow->setContentsMargins(0, 0, 0, 0);
    playerRow->setSpacing(0);

    m_sidePanelButton = new QPushButton(m_playerContainer);
    m_sidePanelButton->setObjectName("SidePanelEdge");
    m_sidePanelButton->setFixedWidth(16);
    m_sidePanelButton->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    m_sidePanelButton->setIconSize(QSize(18, 18));
    m_sidePanelButton->setCursor(Qt::PointingHandCursor);
    m_sidePanelButton->setFocusPolicy(Qt::NoFocus);
    // Route through the QAction so the edge strip, menu item and shortcut
    // share one code path.
    connect(m_sidePanelButton, &QPushButton::clicked, this, [this] {
        if (m_actToggleSidePanel)
            m_actToggleSidePanel->trigger();
    });
    playerRow->addWidget(m_sidePanelButton);
    playerRow->addWidget(buildRightPanel(), 1);
    splitter->addWidget(m_playerContainer);
    // Stretch factors live on each widget's size policy, so they follow
    // the widgets when applySidePanelPosition() reorders the splitter.
    splitter->setStretchFactor(0, 1);   // side panel: 1 part
    splitter->setStretchFactor(1, 3);   // player    : 3 parts
    splitter->setSizes({340, 940});
    splitter->setChildrenCollapsible(false);

    root->addWidget(splitter);

    applySidePanelPosition(m_sidePanelOnRight);
    m_leftPanel->setVisible(m_sidePanelVisible);

    // ---- Fullscreen title OSD ----
    // Parented directly to the MainWindow (the top-level window), NOT to the
    // right panel — this mirrors exactly how m_controlsBar is made to float
    // above the mpv surface in fullscreen. The video lives in an embedded
    // native (WS_DISABLED) mpv child HWND that sits inside the right panel; a
    // plain Qt child of that panel would be occluded by the native window.
    // m_controlsBar dodges this by reparenting to `this` and calling raise()
    // when fullscreen starts (see onToggleFullscreen). We give the title the
    // SAME treatment from the outset: it's a non-native sibling of the mpv
    // HWND's ancestors, lives on the top-level window's surface, and raise()
    // keeps it painted above the video. Hidden until fullscreen.
    m_fsTitleLabel = new QLabel(this);
    m_fsTitleLabel->setObjectName("FsTitleOsd");
    m_fsTitleLabel->setStyleSheet(
        "background: rgba(0,0,0,160); color: #fff; font-size: 18px;"
        " padding: 8px 14px; border-radius: 8px;");
    m_fsTitleLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_fsTitleLabel->setFocusPolicy(Qt::NoFocus);
    m_fsTitleLabel->hide();
}

// ----------------------------------------
// Left panel: search + playlist + meta
// ----------------------------------------
// Small helper: a flat, round, icon-only button used in the toolbars.
static QPushButton* makeIconButton(char16_t glyph, const QString& tip,
                                   int diameter = 36, int iconPx = 20,
                                   QColor color = QColor())
{
    // Default (invalid) colour → the theme's normal icon grey. Evaluated
    // per call so the right colour is used for the active theme; live
    // theme switches recolour via MainWindow::refreshIcons().
    if (!color.isValid())
        color = ThemeManager::iconColor();
    auto* btn = new QPushButton;
    btn->setIcon(Icons::icon(glyph, color, iconPx));
    btn->setIconSize(QSize(iconPx, iconPx));
    btn->setFixedSize(diameter, diameter);
    btn->setProperty("iconButton", true);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setToolTip(tip);
    btn->setAccessibleName(tip);   // screen-reader + UI-automation label
    return btn;
}

QWidget* MainWindow::buildLeftPanel()
{
    auto* panel  = new QWidget;
    panel->setMinimumWidth(300);
    panel->setMaximumWidth(460);
    auto* layout = new QVBoxLayout(panel);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(10);

    // ---- Search + Add / Remove ----
    auto* searchRow = new QHBoxLayout;
    searchRow->setSpacing(6);

    m_searchEdit = new QLineEdit;
    m_searchEdit->setPlaceholderText("제목 검색…");
    // Searching remains one-click away, but the field is no longer selected
    // merely because it is the first widget in the tab chain.
    m_searchEdit->setFocusPolicy(Qt::ClickFocus);
    m_searchEdit->setClearButtonEnabled(true);
    m_searchEdit->addAction(Icons::icon(Icons::Search, ThemeManager::iconMuted(), 18),
                            QLineEdit::LeadingPosition);
    searchRow->addWidget(m_searchEdit);

    m_addButton = makeIconButton(Icons::Add, "영상 파일 추가");
    connect(m_addButton, &QPushButton::clicked, this, &MainWindow::onAddFiles);
    searchRow->addWidget(m_addButton);

    m_addFolderButton = makeIconButton(Icons::FolderOpen, "폴더 추가 (하위까지 스캔)");
    connect(m_addFolderButton, &QPushButton::clicked, this, &MainWindow::onAddFolder);
    searchRow->addWidget(m_addFolderButton);

    m_removeButton = makeIconButton(Icons::Delete, "선택 항목 제거",
                                    36, 20, ThemeManager::danger());
    connect(m_removeButton, &QPushButton::clicked, this, &MainWindow::onRemoveSelected);
    searchRow->addWidget(m_removeButton);

    layout->addLayout(searchRow);

    // ---- Rating filter row ----
    {
        auto* filterRow = new QHBoxLayout;
        filterRow->setSpacing(6);

        auto* starLabel = new QLabel("최소 평점");
        starLabel->setToolTip("이 점수 이상인 영상만 목록에 표시합니다");
        filterRow->addWidget(starLabel);

        m_minRatingSpinBox = new QSpinBox;
        m_minRatingSpinBox->setRange(0, 100);
        m_minRatingSpinBox->setSingleStep(5);
        m_minRatingSpinBox->setValue(0);
        m_minRatingSpinBox->setSpecialValueText("전체");   // 0 → "전체" 표시
        m_minRatingSpinBox->setButtonSymbols(QAbstractSpinBox::NoButtons);
        m_minRatingSpinBox->setAlignment(Qt::AlignCenter);
        m_minRatingSpinBox->setFixedWidth(70);
        m_minRatingSpinBox->setToolTip("스크롤 또는 입력 · 0 = 전체 표시");
        filterRow->addWidget(m_minRatingSpinBox);

        auto* resetBtn = new QPushButton("초기화");
        resetBtn->setToolTip("점수 필터 해제");
        connect(resetBtn, &QPushButton::clicked, this, [this] {
            m_minRatingSpinBox->setValue(0);
        });
        filterRow->addWidget(resetBtn);
        filterRow->addStretch();

        layout->addLayout(filterRow);
    }

    // ---- Playlist ----
    m_playlistModel = new PlaylistModel(this);

    auto* playlistHeader = new QHBoxLayout;
    auto* playlistTitle = new QLabel("재생목록", panel);
    playlistTitle->setProperty("sectionTitle", true);
    playlistHeader->addWidget(playlistTitle);
    playlistHeader->addStretch();

    m_clearPlaylistButton = new QPushButton("전체 삭제", panel);
    m_clearPlaylistButton->setObjectName("ClearPlaylistButton");
    m_clearPlaylistButton->setIcon(
        Icons::icon(Icons::Delete, ThemeManager::danger(), 18));
    m_clearPlaylistButton->setToolTip(
        "검색·평점 필터에 숨겨진 항목을 포함해 재생목록 전체 삭제\n"
        "원본 영상 파일은 삭제하지 않습니다");
    m_clearPlaylistButton->setFocusPolicy(Qt::NoFocus);
    m_clearPlaylistButton->setEnabled(false);
    connect(m_clearPlaylistButton, &QPushButton::clicked,
            this, &MainWindow::onClearPlaylist);
    connect(m_playlistModel, &QAbstractItemModel::modelReset, this, [this] {
        m_clearPlaylistButton->setEnabled(m_playlistModel->totalItemCount() > 0);
    });
    playlistHeader->addWidget(m_clearPlaylistButton);
    layout->addLayout(playlistHeader);

    m_playlistView = new QListView;
    m_playlistView->setModel(m_playlistModel);
    m_playlistView->setItemDelegate(new PlaylistItemDelegate(m_playlistView));
    // ExtendedSelection: Ctrl+click toggles, Shift+click range-selects.
    // Enables bulk remove from the playlist.
    m_playlistView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_playlistView->setAlternatingRowColors(true);
    m_playlistView->setMinimumHeight(120);
    m_playlistView->setAcceptDrops(true);
    m_playlistView->setDropIndicatorShown(true);
    m_playlistView->setUniformItemSizes(true);
    m_playlistView->installEventFilter(this);
    layout->addWidget(m_playlistView, 1);   // stretch factor 1

    // Apply the persisted view mode (list vs. thumbnail grid) now that
    // both the model and view exist. Selection / double-click / drag-drop
    // are wired later in setupConnections and stay valid in either mode.
    applyPlaylistViewMode(m_playlistGridMode);

    // Keep the library visually dominant. Thumbnail/metadata/bookmarks live
    // in one collapsible inspector and stay out of the way until requested.
    m_detailsToggleButton = new QPushButton("상세 정보", panel);
    m_detailsToggleButton->setObjectName("DetailsToggle");
    m_detailsToggleButton->setCheckable(true);
    m_detailsToggleButton->setFocusPolicy(Qt::NoFocus);
    m_detailsToggleButton->setToolTip("선택한 영상의 썸네일, 메모와 북마크 표시");
    layout->addWidget(m_detailsToggleButton);

    m_detailsTabs = new QTabWidget(panel);
    m_detailsTabs->setObjectName("DetailsTabs");
    m_detailsTabs->setDocumentMode(true);
    m_detailsTabs->setMaximumHeight(330);

    // ---- Thumbnail tab ----
    auto* thumbPage = new QWidget(m_detailsTabs);
    auto* thumbLayout = new QVBoxLayout(thumbPage);
    thumbLayout->setContentsMargins(10, 10, 10, 10);
    thumbLayout->setSpacing(8);

    m_thumbnailLabel = new ThumbnailLabel("미리보기 없음");
    m_thumbnailLabel->setObjectName("ThumbnailPreview");
    m_thumbnailLabel->setAlignment(Qt::AlignCenter);
    m_thumbnailLabel->setMinimumHeight(170);
    m_thumbnailLabel->setScaledContents(false);
    m_thumbnailLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    m_thumbnailLabel->setToolTip("더블클릭하여 크게 보기");
    thumbLayout->addWidget(m_thumbnailLabel, 1);

    auto* thumbBtnRow = new QHBoxLayout;
    thumbBtnRow->setSpacing(6);
    m_importThumbButton = new QPushButton("이미지 가져오기");
    m_importThumbButton->setIcon(Icons::icon(Icons::Image, ThemeManager::iconColor(), 18));
    m_importThumbButton->setToolTip("JPG/PNG 파일을 썸네일로 지정");
    thumbBtnRow->addWidget(m_importThumbButton);
    m_autoThumbButton = new QPushButton("자동 생성");
    m_autoThumbButton->setIcon(Icons::icon(Icons::AutoFixHigh, ThemeManager::iconColor(), 18));
    m_autoThumbButton->setToolTip("영상 10% 지점에서 썸네일 자동 캡처");
    thumbBtnRow->addWidget(m_autoThumbButton);
    thumbLayout->addLayout(thumbBtnRow);
    m_detailsTabs->addTab(thumbPage, "썸네일");

    // ---- Rating and memo tab ----
    auto* metaPage = new QWidget(m_detailsTabs);
    auto* metaLayout = new QVBoxLayout(metaPage);
    metaLayout->setContentsMargins(10, 10, 10, 10);
    metaLayout->setSpacing(8);

    auto* ratingRow = new QHBoxLayout;
    ratingRow->setSpacing(6);
    ratingRow->addWidget(new QLabel("평점"));
    m_ratingSpinBox = new QSpinBox;
    m_ratingSpinBox->setRange(0, 100);
    m_ratingSpinBox->setSingleStep(5);
    m_ratingSpinBox->setValue(0);
    m_ratingSpinBox->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_ratingSpinBox->setAlignment(Qt::AlignCenter);
    m_ratingSpinBox->setFixedWidth(64);
    m_ratingSpinBox->setToolTip("0 – 100 · 스크롤 또는 입력");
    ratingRow->addWidget(m_ratingSpinBox);
    auto* ratingMax = new QLabel("/ 100");
    ratingMax->setProperty("secondaryText", true);
    ratingRow->addWidget(ratingMax);
    ratingRow->addStretch();
    metaLayout->addLayout(ratingRow);

    m_memoEdit = new QTextEdit;
    m_memoEdit->setPlaceholderText("메모 / 감상…");
    metaLayout->addWidget(m_memoEdit, 1);

    m_saveButton = new QPushButton("저장");
    m_saveButton->setObjectName("AccentButton");
    m_saveButton->setIcon(Icons::icon(Icons::Save, ThemeManager::onAccent(), 18));
    m_saveButton->setToolTip("평점과 메모 저장");
    metaLayout->addWidget(m_saveButton);
    m_detailsTabs->addTab(metaPage, "메모");

    // ---- Bookmark tab ----
    auto* bookmarkPage = new QWidget(m_detailsTabs);
    auto* bmLayout = new QVBoxLayout(bookmarkPage);
    bmLayout->setContentsMargins(10, 10, 10, 10);
    bmLayout->setSpacing(8);

    m_bookmarkList = new QListWidget;
    m_bookmarkList->setToolTip("더블클릭으로 해당 위치로 이동");
    bmLayout->addWidget(m_bookmarkList, 1);

    auto* bmBtnRow = new QHBoxLayout;
    bmBtnRow->setSpacing(6);
    m_addBookmarkButton = new QPushButton("현재 위치 추가");
    m_addBookmarkButton->setIcon(
        Icons::icon(Icons::BookmarkAdd, ThemeManager::iconColor(), 18));
    m_addBookmarkButton->setToolTip("현재 위치 추가 (Ctrl+B)");
    bmBtnRow->addWidget(m_addBookmarkButton, 1);
    m_removeBookmarkButton = new QPushButton("삭제");
    m_removeBookmarkButton->setIcon(
        Icons::icon(Icons::Delete, ThemeManager::danger(), 18));
    m_removeBookmarkButton->setToolTip("선택한 북마크 삭제");
    bmBtnRow->addWidget(m_removeBookmarkButton);
    bmLayout->addLayout(bmBtnRow);
    m_detailsTabs->addTab(bookmarkPage, "북마크");

    layout->addWidget(m_detailsTabs);

    const bool detailsExpanded =
        QSettings().value("ui/detailsExpanded", false).toBool();
    m_detailsToggleButton->setChecked(detailsExpanded);
    m_detailsTabs->setVisible(detailsExpanded);
    m_detailsToggleButton->setIcon(Icons::icon(
        detailsExpanded ? Icons::ExpandLess : Icons::ExpandMore,
        ThemeManager::iconMuted(), 20));
    connect(m_detailsToggleButton, &QPushButton::toggled,
            this, [this](bool expanded) {
                m_detailsTabs->setVisible(expanded);
                m_detailsToggleButton->setIcon(Icons::icon(
                    expanded ? Icons::ExpandLess : Icons::ExpandMore,
                    ThemeManager::iconMuted(), 20));
                QSettings().setValue("ui/detailsExpanded", expanded);
            });

    return panel;
}

// ----------------------------------------
// Playlist view mode (list vs. thumbnail grid)
// ----------------------------------------
//
// Reconfigures the existing m_playlistView in place. We deliberately do
// NOT touch the model, selection model, drag-drop flags or event filter
// here — only presentation — so double-click-to-play and the index-sheet
// drag/drop keep working in both modes.
//
// GRID uses Static movement + Adjust resize so the user can't drag-
// reorder items and the cells reflow when the panel is resized.
void MainWindow::applyPlaylistViewMode(bool grid)
{
    if (!m_playlistView)
        return;

    m_playlistGridMode = grid;

    if (grid)
    {
        m_playlistView->setViewMode(QListView::IconMode);
        m_playlistView->setIconSize(QSize(160, 90));
        m_playlistView->setGridSize(QSize(184, 140));
        m_playlistView->setResizeMode(QListView::Adjust);
        m_playlistView->setMovement(QListView::Static);
        m_playlistView->setFlow(QListView::LeftToRight);
        m_playlistView->setWrapping(true);
        m_playlistView->setWordWrap(true);
        m_playlistView->setSpacing(8);
        m_playlistView->setUniformItemSizes(true);
    }
    else
    {
        m_playlistView->setViewMode(QListView::ListMode);
        m_playlistView->setIconSize(QSize());   // no icon column in list mode
        m_playlistView->setGridSize(QSize());
        m_playlistView->setResizeMode(QListView::Fixed);
        m_playlistView->setMovement(QListView::Static);
        m_playlistView->setFlow(QListView::TopToBottom);
        m_playlistView->setWrapping(false);
        m_playlistView->setWordWrap(false);
        m_playlistView->setSpacing(2);
        m_playlistView->setUniformItemSizes(true);
    }
}

// ----------------------------------------
// Right panel: video surface + controls
// ----------------------------------------
QWidget* MainWindow::buildRightPanel()
{
    m_rightPanel   = new QWidget;
    auto* panel    = m_rightPanel;
    auto* layout   = new QVBoxLayout(panel);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);

    m_mpvWidget = new MpvPlayerWidget(panel);
    m_mpvWidget->setMinimumSize(640, 360);
    m_mpvWidget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    // Drag-and-drop onto the video area = add to playlist AND play immediately
    // (dropping onto the playlist only adds — see eventFilter). The embedded
    // mpv HWND is WS_DISABLED, so OLE drop falls through to this widget's HWND.
    m_mpvWidget->setAcceptDrops(true);
    m_mpvWidget->installEventFilter(this);
    layout->addWidget(m_mpvWidget, 1);

    m_controlsBar = buildControlsBar();
    layout->addWidget(m_controlsBar);

    return panel;
}

// ----------------------------------------
// Controls bar (seek, transport, volume, upscale)
// ----------------------------------------
QWidget* MainWindow::buildControlsBar()
{
    const QColor kIcon = ThemeManager::iconColor();   // normal icon colour

    auto* bar = new QFrame;
    bar->setObjectName("ControlsBar");
    bar->setFixedHeight(96);

    auto* vl = new QVBoxLayout(bar);
    vl->setContentsMargins(16, 8, 16, 10);
    vl->setSpacing(8);

    // ---- Seek row: elapsed/total + slider ----
    auto* seekRow = new QHBoxLayout;
    seekRow->setSpacing(10);

    m_timeLabel = new QLabel("00:00 / 00:00");
    m_timeLabel->setObjectName("TimeLabel");
    m_timeLabel->setMinimumWidth(120);
    m_timeLabel->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    seekRow->addWidget(m_timeLabel);

    m_seekSlider = new QSlider(Qt::Horizontal);
    m_seekSlider->setRange(0, 0);
    m_seekSlider->setSingleStep(5);
    m_seekSlider->setPageStep(30);
    m_seekSlider->setTracking(false);   // don't seek on every pixel move
    // Don't steal arrow keys — our QAction shortcuts handle relative seek.
    m_seekSlider->setFocusPolicy(Qt::NoFocus);
    // Click-on-groove = jump-to-here (absolute), not pageStep nudge.
    {
        // QProxyStyle(QStyle*) takes ownership of the supplied style.  The
        // widget currently inherits QApplication's global style, so passing
        // m_seekSlider->style() here would transfer ownership of that shared
        // object to this one slider.  Create an independent base-style
        // instance by key instead.
        auto* proxy = new AbsoluteSliderStyle(
            QApplication::style()->name());
        proxy->setParent(m_seekSlider);
        m_seekSlider->setStyle(proxy);
    }
    // Hover thumbnail preview: track bare mouse moves (no button held) and
    // observe them via eventFilter. Tracking + the filter only OBSERVE — we
    // return false so QSlider's own click/drag seek behaviour is untouched.
    m_seekSlider->setMouseTracking(true);
    m_seekSlider->installEventFilter(this);
    seekRow->addWidget(m_seekSlider, 1);

    vl->addLayout(seekRow);

    // ---- Transport row: [volume] --- [prev play stop next] --- [extras] ----
    auto* row = new QHBoxLayout;
    row->setSpacing(8);

    // Left group: mute toggle + volume slider
    m_volumeButton = makeIconButton(Icons::VolumeUp, "음소거", 32, 18, kIcon);
    m_volumeButton->setFocusPolicy(Qt::NoFocus);
    row->addWidget(m_volumeButton);

    m_volumeSlider = new QSlider(Qt::Horizontal);
    m_volumeSlider->setRange(0, 100);
    // Restore the last-used volume rather than resetting on every launch —
    // matches the persistence of every other playback knob (upscale,
    // repeat, speed, filters …).
    m_lastVolume = QSettings().value("playback/volume", 80).toInt();
    m_volumeSlider->setValue(m_lastVolume);
    m_volumeSlider->setFixedWidth(104);
    m_volumeSlider->setFocusPolicy(Qt::NoFocus);
    m_volumeSlider->setToolTip("볼륨 (Up/Down 키로 ±5)");
    row->addWidget(m_volumeSlider);

    row->addStretch();

    // Center group: only the essential transport controls remain visible.
    // Less-frequent frame/A-B/upscale tools live in the overflow panel.
    m_prevButton      = makeIconButton(Icons::SkipPrevious, "이전", 40, 24, kIcon);
    m_playPauseButton = makeIconButton(Icons::PlayArrow, "재생/일시정지", 46, 28,
                                       ThemeManager::onAccent());
    m_playPauseButton->setObjectName("PrimaryButton");
    m_stopButton      = makeIconButton(Icons::Stop, "정지", 40, 24, kIcon);
    m_nextButton      = makeIconButton(Icons::SkipNext, "다음", 40, 24, kIcon);
    for (auto* btn : { m_prevButton, m_playPauseButton,
                       m_stopButton, m_nextButton })
    {
        btn->setFocusPolicy(Qt::NoFocus);
        row->addWidget(btn);
    }

    row->addStretch();

    // ---- Overflow playback-tools panel ----
    m_moreButton = makeIconButton(Icons::MoreHoriz, "재생 도구", 40, 24, kIcon);
    m_moreButton->setObjectName("MoreButton");
    m_moreButton->setFocusPolicy(Qt::NoFocus);

    auto* toolsMenu = new QMenu(m_moreButton);
    toolsMenu->setObjectName("PlaybackToolsMenu");
    auto* toolsPanel = new QWidget(toolsMenu);
    toolsPanel->setObjectName("PlaybackToolsPanel");
    toolsPanel->setMinimumWidth(390);
    auto* toolsLayout = new QVBoxLayout(toolsPanel);
    toolsLayout->setContentsMargins(14, 12, 14, 14);
    toolsLayout->setSpacing(9);

    auto makeToolLabel = [toolsPanel](const QString& text) {
        auto* label = new QLabel(text, toolsPanel);
        label->setProperty("toolLabel", true);
        return label;
    };
    auto makeLabeledTool = [toolsPanel, kIcon](char16_t glyph,
                                               const QString& text,
                                               const QString& tip) {
        auto* button = new QPushButton(text, toolsPanel);
        button->setIcon(Icons::icon(glyph, kIcon, 18));
        button->setIconSize(QSize(18, 18));
        button->setCursor(Qt::PointingHandCursor);
        button->setFocusPolicy(Qt::NoFocus);
        button->setToolTip(tip);
        return button;
    };

    toolsLayout->addWidget(makeToolLabel("재생 설정"));
    auto* settingsRow = new QHBoxLayout;
    settingsRow->setSpacing(8);
    m_speedCombo = new QComboBox(toolsPanel);
    for (const QString& speed : { "0.5×", "0.75×", "1.0×", "1.25×",
                                  "1.5×", "1.75×", "2.0×" })
        m_speedCombo->addItem(speed);
    m_speedCombo->setCurrentIndex(2);
    m_speedCombo->setToolTip("재생 속도 (+ / − 로도 조절)");
    settingsRow->addWidget(new QLabel("속도", toolsPanel));
    settingsRow->addWidget(m_speedCombo, 1);

    // Item order matches MpvPlayerWidget::UpscaleMode exactly.
    m_upscaleCombo = new QComboBox(toolsPanel);
    m_upscaleCombo->addItem("업스케일 끄기");
    m_upscaleCombo->addItem("표준 업스케일");
    m_upscaleCombo->addItem("NVIDIA NIS");
    m_upscaleCombo->setToolTip(
        "끄기: 빠름 (bilinear)\n"
        "표준: Lanczos + 가벼운 샤프닝\n"
        "NVIDIA NIS: 적응형 업스케일 + 샤프닝");
    settingsRow->addWidget(m_upscaleCombo, 2);
    toolsLayout->addLayout(settingsRow);

    toolsLayout->addWidget(makeToolLabel("정밀 탐색"));
    auto* frameRow = new QHBoxLayout;
    frameRow->setSpacing(8);
    m_frameBackButton = makeLabeledTool(
        Icons::NavigateBefore, "이전 프레임", "이전 프레임 (,)");
    m_frameFwdButton = makeLabeledTool(
        Icons::NavigateNext, "다음 프레임", "다음 프레임 (.)");
    frameRow->addWidget(m_frameBackButton, 1);
    frameRow->addWidget(m_frameFwdButton, 1);
    toolsLayout->addLayout(frameRow);

    toolsLayout->addWidget(makeToolLabel("A-B 구간 반복"));
    auto* abRow = new QHBoxLayout;
    abRow->setSpacing(8);
    m_abAButton = makeLabeledTool(Icons::Flag, "시작 A", "구간 시작 A 설정 ([)");
    m_abBButton = makeLabeledTool(Icons::Flag, "끝 B", "구간 끝 B 설정 (])");
    m_abClearButton = makeLabeledTool(Icons::Remove, "해제", "A-B 구간 해제 (\\)");
    abRow->addWidget(m_abAButton, 1);
    abRow->addWidget(m_abBButton, 1);
    abRow->addWidget(m_abClearButton, 1);
    toolsLayout->addLayout(abRow);

    auto* utilityRow = new QHBoxLayout;
    utilityRow->setSpacing(8);
    m_repeatButton = makeLabeledTool(
        Icons::Repeat, "반복 없음", "반복: 없음 → 1편 → 전체");
    m_screenshotButton = makeLabeledTool(
        Icons::PhotoCamera, "프레임 캡처", "현재 프레임을 썸네일로 저장");
    utilityRow->addWidget(m_repeatButton, 1);
    utilityRow->addWidget(m_screenshotButton, 1);
    toolsLayout->addLayout(utilityRow);

    auto* toolsAction = new QWidgetAction(toolsMenu);
    toolsAction->setDefaultWidget(toolsPanel);
    toolsMenu->addAction(toolsAction);
    m_moreButton->setMenu(toolsMenu);
    row->addWidget(m_moreButton);

    vl->addLayout(row);

    return bar;
}

// ============================================================
// Signal / slot wiring
// ============================================================

void MainWindow::setupConnections()
{
    // ---- Playlist management ----
    connect(m_searchEdit, &QLineEdit::textChanged,
            this, &MainWindow::onSearchTextChanged);

    connect(m_minRatingSpinBox, &QSpinBox::valueChanged,
            this, [this](int value) {
                m_playlistModel->setMinRating(value);
                QSettings().setValue("filter/minRating", value);
            });

    connect(m_playlistView->selectionModel(),
            &QItemSelectionModel::currentChanged,
            this, &MainWindow::onPlaylistItemSelected);

    connect(m_playlistView, &QListView::doubleClicked,
            this, &MainWindow::onPlaylistItemDoubleClicked);

    // ---- Metadata ----
    connect(m_saveButton, &QPushButton::clicked,
            this, &MainWindow::onSaveMetadata);

    // Track rating/memo edits as dirty so flushPendingMetaEdits() can
    // auto-save them when the user switches rows. m_suppressMetaDirty is
    // set while loadCurrentItem populates the widgets, otherwise every
    // selection would immediately look dirty.
    connect(m_ratingSpinBox, &QSpinBox::valueChanged, this, [this](int) {
        if (!m_suppressMetaDirty && m_currentItem.has_value())
        {
            m_metaDirty      = true;
            m_metaDirtyForId = m_currentItem->id;
        }
    });
    connect(m_memoEdit, &QTextEdit::textChanged, this, [this]() {
        if (!m_suppressMetaDirty && m_currentItem.has_value())
        {
            m_metaDirty      = true;
            m_metaDirtyForId = m_currentItem->id;
        }
    });

    // ---- Bookmarks ----
    connect(m_addBookmarkButton, &QPushButton::clicked,
            this, &MainWindow::onAddBookmark);
    connect(m_removeBookmarkButton, &QPushButton::clicked,
            this, &MainWindow::onRemoveBookmark);
    connect(m_bookmarkList, &QListWidget::itemDoubleClicked,
            this, &MainWindow::onBookmarkActivated);
    // Right-click context menu = delete the bookmark under the cursor.
    m_bookmarkList->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_bookmarkList, &QListWidget::customContextMenuRequested,
            this, [this](const QPoint& pos) {
                auto* item = m_bookmarkList->itemAt(pos);
                if (!item)
                    return;
                m_bookmarkList->setCurrentItem(item);
                QMenu menu(this);
                QAction* del = menu.addAction("삭제");
                if (menu.exec(m_bookmarkList->mapToGlobal(pos)) == del)
                    onRemoveBookmark();
            });

    // ---- Transport ----
    connect(m_prevButton,      &QPushButton::clicked,
            this, &MainWindow::onPlayPrevious);
    connect(m_playPauseButton, &QPushButton::clicked,
            this, &MainWindow::onPlayPauseRequested);
    connect(m_stopButton, &QPushButton::clicked, this, &MainWindow::stopPlayback);
    connect(m_nextButton,      &QPushButton::clicked,
            this, &MainWindow::onPlayNext);

    // ---- Seek slider ----
    connect(m_seekSlider, &QSlider::sliderPressed,
            this, &MainWindow::onSeekSliderPressed);
    connect(m_seekSlider, &QSlider::sliderReleased,
            this, &MainWindow::onSeekSliderReleased);

    // ---- Volume ----
    // One signal feeds both mpv (live audible change) and QSettings (so the
    // next launch restores the level).
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int v) {
        m_mpvWidget->setVolume(v);
        QSettings().setValue("playback/volume", v);
    });

    // Reflect the level on the mute-button icon (off / down / up).
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int v) {
        const QColor c = ThemeManager::iconColor();
        const char16_t g = (v == 0)  ? Icons::VolumeOff
                          : (v < 50)  ? Icons::VolumeDown
                                      : Icons::VolumeUp;
        m_volumeButton->setIcon(Icons::icon(g, c, 18));
        if (v > 0)
            m_lastVolume = v;   // remember for un-mute
    });

    // Mute toggle: 0 ↔ last non-zero level.
    connect(m_volumeButton, &QPushButton::clicked, this, [this] {
        if (m_volumeSlider->value() > 0)
            m_volumeSlider->setValue(0);
        else
            m_volumeSlider->setValue(m_lastVolume > 0 ? m_lastVolume : 80);
    });

    // ---- Auto theme: follow the OS light/dark scheme live ----
    // Only acts when the theme mode is "자동"; otherwise the explicit
    // Dark/Light choice wins and we ignore system changes.
    connect(qApp->styleHints(), &QStyleHints::colorSchemeChanged,
            this, [this](Qt::ColorScheme) {
                if (ThemeManager::theme() == ThemeManager::Theme::Auto)
                {
                    ThemeManager::apply(*qApp);
                    refreshIcons();
                }
            });

    // ---- Upscaling ----
    // Combo index matches MpvPlayerWidget::UpscaleMode (Off=0,
    // Standard=1, NvidiaNis=2) by construction — see the item-add
    // block in setupUI. Persist the chosen mode on every change so
    // the next launch restores it.
    connect(m_upscaleCombo,
            QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int index) {
                const auto mode = static_cast<MpvPlayerWidget::UpscaleMode>(index);
                m_mpvWidget->setUpscaleMode(mode);
                QSettings().setValue("playback/upscaleMode", index);
            });

    // ---- Repeat ----
    connect(m_repeatButton, &QPushButton::clicked,
            this, &MainWindow::onRepeatClicked);
    updateRepeatButton();   // initialise label

    // ---- Playback speed ----
    connect(m_speedCombo,
            QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onSpeedChanged);

    // ---- A-B repeat ----
    connect(m_abAButton,     &QPushButton::clicked, this, &MainWindow::onSetPointA);
    connect(m_abBButton,     &QPushButton::clicked, this, &MainWindow::onSetPointB);
    connect(m_abClearButton, &QPushButton::clicked, this, &MainWindow::onClearAB);
    updateABButtons();      // initialise armed-state visuals

    // ---- Frame stepping ----
    connect(m_frameBackButton, &QPushButton::clicked, this, &MainWindow::onFrameBackStep);
    connect(m_frameFwdButton,  &QPushButton::clicked, this, &MainWindow::onFrameStep);

    // ---- Thumbnail ----
    connect(m_screenshotButton,    &QPushButton::clicked,
            this, &MainWindow::onTakeScreenshot);
    connect(m_importThumbButton,   &QPushButton::clicked,
            this, &MainWindow::onImportThumbnail);
    connect(m_autoThumbButton,     &QPushButton::clicked,
            this, &MainWindow::onAutoThumbnail);
    m_autoThumbnailTimer = new QTimer(this);
    m_autoThumbnailTimer->setSingleShot(true);
    connect(m_autoThumbnailTimer, &QTimer::timeout,
            this, &MainWindow::tryStartPendingAutoThumbnail);
    // 썸네일 영역 더블클릭으로도 이미지 가져오기
    m_thumbnailLabel->installEventFilter(this);

    // ---- MPV events → UI ----
    connect(m_mpvWidget, &MpvPlayerWidget::positionChanged,
            this, &MainWindow::onPositionChanged);
    connect(m_mpvWidget, &MpvPlayerWidget::durationChanged,
            this, &MainWindow::onDurationChanged);
    connect(m_mpvWidget, &MpvPlayerWidget::pauseStateChanged,
            this, &MainWindow::onPauseStateChanged);
    connect(m_mpvWidget, &MpvPlayerWidget::fileEnded,
            this, &MainWindow::onFileEnded);

    connect(m_mpvWidget, &MpvPlayerWidget::fileLoaded,
            this, &MainWindow::onFileLoaded);
    connect(m_mpvWidget, &MpvPlayerWidget::fileFailed,
            this, &MainWindow::onFileFailed);
    connect(m_mpvWidget, &MpvPlayerWidget::playbackRestarted, this, [this] {
        if (!m_indexSheetJob)
            m_capturePosition.reset();
    });

    // ---- Mouse gestures over the video ----
    // Wheel → volume. Drive the slider (not setVolume directly): the
    // slider's valueChanged is already wired to mpv volume *and* the
    // mute-button icon, so going through it keeps everything in sync.
    // One notch = 5 volume units, clamped to the slider's 0..100 range.
    connect(m_mpvWidget, &MpvPlayerWidget::wheelVolumeStep,
            this, [this](int steps) {
                m_volumeSlider->setValue(
                    qBound(0, m_volumeSlider->value() + steps * 5, 100));
            });

    // Double-click → toggle fullscreen. onToggleFullscreen already
    // handles both directions (enter when windowed, exit when full).
    connect(m_mpvWidget, &MpvPlayerWidget::doubleClicked,
            this, &MainWindow::onToggleFullscreen);

    // Apply initial volume to mpv once it's running
    m_mpvWidget->setVolume(m_volumeSlider->value());
}

// ============================================================
// Slots — playlist management
// ============================================================

void MainWindow::onAddFiles()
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
        "Select Video Files",
        startDir,
        videoFileDialogFilter()
    );

    if (files.isEmpty())
        return;

    // Persist the folder of the first selected file so the next open
    // dialog lands in the same spot.
    s.setValue("dialog/lastAddDir", QFileInfo(files.first()).absolutePath());

    // Guard: DB must be ready before we do anything
    if (!m_db.isInitialized())
    {
        QMessageBox::critical(this, "Database Error",
            "The database is not initialised — cannot add files.\n\n"
            "Check the log file for details:\n" +
            QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) +
            "/app.log");
        return;
    }

    qDebug() << "[Playlist] Adding" << files.size() << "file(s)";

    int added   = 0;
    int skipped = 0;   // already in DB (UNIQUE constraint)
    int paired  = 0;   // new entries that got a sibling "_index.*" sheet

    for (const QString& file : files)
    {
        // Auto-detect "<basename>_index.jpg|png|..." living next to the
        // video and attach it as the thumbnail on first insert.
        const QString indexSheet = findIndexSheetFor(file);

        const bool inserted = m_db.addMediaFile(file, indexSheet);
        if (inserted)
        {
            ++added;
            if (!indexSheet.isEmpty())
            {
                ++paired;
                qDebug() << "[Playlist] auto-paired index sheet:" << indexSheet;
            }
        }
        else
        {
            ++skipped;
        }
    }

    refreshPlaylist();

    const int total = m_playlistModel->rowCount();
    statusBar()->showMessage(
        QString("Added %1 new (index: %2)  |  %3 duplicate  |  total: %4")
            .arg(added).arg(paired).arg(skipped).arg(total),
        8000);
}

// ------------------------------------------------------------
// Recursively scan a folder for videos and add every new one to the
// playlist.  Pairs each video with its "<basename>_index.*" sibling
// when present (via findIndexSheetFor), matching the manual-add
// behaviour.
//
// A wait cursor is shown during the scan — networked folders (NAS,
// mapped drives) can be slow to traverse.
// ------------------------------------------------------------
void MainWindow::onAddFolder()
{
    if (!m_db.isInitialized())
    {
        QMessageBox::critical(this, "Database Error",
            "The database is not initialised — cannot add files.\n\n"
            "Check the log file for details:\n" +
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

    qDebug() << "[Playlist] Scanning folder recursively:" << folder;

    // NAS / mapped-drive scans can take a while — show a wait cursor
    // and guarantee restoration even if anything below throws.
    QApplication::setOverrideCursor(Qt::WaitCursor);
    struct CursorGuard
    {
        ~CursorGuard() { QApplication::restoreOverrideCursor(); }
    } cursorGuard;

    statusBar()->showMessage(
        QString("폴더 스캔 중: %1").arg(folder), 0);

    int scanned = 0;
    int added   = 0;
    int skipped = 0;
    int paired  = 0;

    // QDir::Files alone would miss hidden files, but QDir::NoDotAndDotDot
    // is implicit for Files.  We leave hidden files out intentionally.
    QDirIterator it(folder,
                    videoNameFilters(),
                    QDir::Files | QDir::Readable,
                    QDirIterator::Subdirectories
                      | QDirIterator::FollowSymlinks);

    while (it.hasNext())
    {
        const QString path = it.next();
        ++scanned;

        const QString indexSheet = findIndexSheetFor(path);

        if (m_db.addMediaFile(path, indexSheet))
        {
            ++added;
            if (!indexSheet.isEmpty())
                ++paired;
        }
        else
        {
            ++skipped;
        }

        // Pump the event loop occasionally so the wait cursor / status
        // bar stay responsive during big scans.
        if ((scanned % 50) == 0)
            QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }

    refreshPlaylist();

    const int total = m_playlistModel->rowCount();
    qDebug().nospace()
        << "[Playlist] folder scan done — scanned=" << scanned
        << " added=" << added << " paired=" << paired
        << " duplicate=" << skipped;

    statusBar()->showMessage(
        QString("폴더 스캔 완료: %1개 검색  |  %2개 추가 (인덱스: %3)  |  %4개 중복  |  전체: %5")
            .arg(scanned).arg(added).arg(paired).arg(skipped).arg(total),
        10000);
}

void MainWindow::onRemoveSelected()
{
    // Collect IDs up-front — row indices become stale the instant we
    // start mutating the model, so we must resolve everything to stable
    // primary keys before touching the DB.
    const QModelIndexList rows =
        m_playlistView->selectionModel()->selectedRows();

    if (rows.isEmpty())
        return;

    QList<int>  idsToRemove;
    QStringList titlesPreview;
    idsToRemove.reserve(rows.size());
    for (const QModelIndex& idx : rows)
    {
        auto item = m_playlistModel->itemAt(idx.row());
        if (!item.has_value())
            continue;
        idsToRemove.append(item->id);
        if (titlesPreview.size() < 5)        // first 5 only — keep dialog compact
            titlesPreview.append(item->title);
    }

    if (idsToRemove.isEmpty())
        return;

    // Confirmation — removal hits the DB immediately with no undo, so a
    // misclick on Delete / the "－" button would wipe entries silently.
    QString detail = titlesPreview.join('\n');
    if (idsToRemove.size() > titlesPreview.size())
        detail += QString("\n… 외 %1개").arg(idsToRemove.size() - titlesPreview.size());

    const auto ans = QMessageBox::question(
        this, "삭제 확인",
        QString("선택한 %1개 항목을 플레이리스트에서 삭제할까요?\n\n%2\n\n"
                "(영상 파일 자체는 삭제되지 않습니다.)")
            .arg(idsToRemove.size()).arg(detail),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (ans != QMessageBox::Yes)
        return;

    if (m_playingItem.has_value()
        && idsToRemove.contains(m_playingItem->id))
        cancelAutoThumbnailJob(true);

    int removed = 0;
    QList<int> removedIds;
    for (int id : idsToRemove)
    {
        if (m_db.removeMediaFile(id))
        {
            ++removed;
            removedIds.append(id);
        }
    }

    // Change playback/selection state only for rows the DB really removed.
    // A failed delete must not make an existing row appear lost in memory.
    if ((m_playingItem && removedIds.contains(m_playingItem->id))
        || (m_loadingItem && removedIds.contains(m_loadingItem->id)))
    {
        m_mpvWidget->stop();
        clearPlaybackState();
    }
    if (m_currentItem.has_value()
        && removedIds.contains(m_currentItem->id))
    {
        m_currentItem.reset();
        m_metaDirty = false;
        m_metaDirtyForId = 0;
        m_ratingSpinBox->setValue(0);
        m_memoEdit->clear();
        m_bookmarkList->clear();
        updateThumbnailDisplay({});
    }

    refreshPlaylist();

    statusBar()->showMessage(
        QString("선택한 %1개 항목을 삭제했습니다").arg(removed), 4000);
}

void MainWindow::onClearPlaylist()
{
    const int total = m_playlistModel->totalItemCount();
    if (total == 0)
        return;

    const auto answer = QMessageBox::question(
        this, "재생목록 전체 삭제",
        QString("재생목록의 모든 항목 %1개를 삭제할까요?\n\n"
                "검색·평점 필터에 숨겨진 항목도 모두 삭제됩니다.\n"
                "저장된 평점, 메모, 북마크와 이어보기 정보도 삭제됩니다.\n"
                "원본 영상 파일은 삭제되지 않습니다.")
            .arg(total),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;

    // Only reset the UI once the transaction has succeeded. A database
    // error must retain both the library and any unsaved metadata edits.
    if (!m_db.clearPlaylist())
    {
        QMessageBox::warning(this, "전체 삭제 실패",
            "재생목록을 삭제하지 못했습니다. 잠시 후 다시 시도해 주세요.");
        return;
    }

    m_mpvWidget->stop();
    m_currentItem.reset();
    clearPlaybackState();
    m_metaDirty = false;
    m_metaDirtyForId = 0;

    m_ratingSpinBox->setValue(0);
    m_memoEdit->clear();
    m_bookmarkList->clear();
    updateThumbnailDisplay({});
    QSettings().remove("playback/lastPlayedId");
    refreshPlaylist();
    statusBar()->showMessage("재생목록 전체를 삭제했습니다", 4000);
}

void MainWindow::onSearchTextChanged(const QString& text)
{
    m_playlistModel->setFilter(text);

    // Persist so the same filter is in place after a restart — users
    // complained that the search box being cleared on every launch
    // forced them to re-type the filter they had been using.
    QSettings().setValue("filter/searchText", text);
}

void MainWindow::onPlaylistItemSelected(const QModelIndex& current,
                                        const QModelIndex& /*previous*/)
{
    if (!current.isValid())
        return;

    if (const auto item = m_playlistModel->itemAt(current.row()))
        (void)selectPlaylistItem(item->id);
}

bool MainWindow::selectPlaylistItem(int mediaId)
{
    // Saving the outgoing rating can remove it from the filtered view.
    // Never reuse a QModelIndex or row number across that operation.
    const bool changing = !m_currentItem || m_currentItem->id != mediaId;
    if (changing && !flushPendingMetaEdits())
    {
        const int prior = m_currentItem ? m_playlistModel->rowForId(m_currentItem->id) : -1;
        m_playlistView->setCurrentIndex(m_playlistModel->index(prior));
        return false;
    }

    const int row = m_playlistModel->rowForId(mediaId);
    const auto item = m_playlistModel->itemAt(row);
    if (!item)
        return false;

    // Replaying the selected file must leave the live editor untouched.
    if (changing)
    {
        m_currentItem = item;
        loadCurrentItem(*item);
        refreshBookmarks();
    }
    if (currentPlaylistRow() != row)
        m_playlistView->setCurrentIndex(m_playlistModel->index(row));
    return true;
}

void MainWindow::onPlaylistItemDoubleClicked(const QModelIndex& index)
{
    if (!index.isValid())
        return;

    // Delegate to playItemAtRow so the "start playback" path is single-
    // sourced (last-played persistence, pause-reset, etc. all live there).
    playItemAtRow(index.row());
}

// ============================================================
// Slots — metadata
// ============================================================

void MainWindow::onSaveMetadata()
{
    if (!m_currentItem.has_value())
    {
        QMessageBox::information(this, "No Selection",
            "Select a video from the playlist first.");
        return;
    }

    const int     rating = m_ratingSpinBox->value();
    const QString memo   = m_memoEdit->toPlainText();

    if (!m_db.updateMetadata(m_currentItem->id, rating, memo))
    {
        QMessageBox::warning(this, "저장 실패",
            "평점과 메모를 데이터베이스에 저장하지 못했습니다.");
        return;
    }

    m_currentItem->rating = rating;
    m_currentItem->memo   = memo;

    m_playlistModel->updateItem(*m_currentItem, /*thumbnailChanged=*/false);

    // Explicit save clears the dirty flag so the auto-flush on the next
    // row switch / close doesn't redundantly re-write the same values.
    m_metaDirty = false;
}

// ============================================================
// Slots — bookmarks (per-video timestamp markers)
// ============================================================

// Reload the bookmark list for the currently SELECTED item. Each row is
// labelled "MM:SS  메모…" and stashes its bookmark id (UserRole) and
// position in seconds (UserRole+1) for the jump/delete handlers.
void MainWindow::refreshBookmarks()
{
    if (!m_bookmarkList)
        return;

    m_bookmarkList->clear();

    if (!m_currentItem.has_value() || !m_db.isInitialized())
        return;

    const auto marks = m_db.getBookmarks(m_currentItem->id);
    for (const auto& b : marks)
    {
        QString label = formatTime(b.position);
        if (!b.note.isEmpty())
            label += "  " + b.note;

        auto* item = new QListWidgetItem(label, m_bookmarkList);
        item->setData(Qt::UserRole,     b.id);
        item->setData(Qt::UserRole + 1, b.position);
    }
}

void MainWindow::onAddBookmark()
{
    // Bookmarks are anchored to a real playback position, so something must
    // be playing. m_playingItem is the actually-playing entry.
    if (!m_playingItem || !isLoadedItem(m_playingItem->id) || !m_db.isInitialized())
    {
        statusBar()->showMessage("재생 중인 영상이 없습니다", 2500);
        return;
    }

    // The modal dialog runs a nested event loop. EOF or an external open
    // may replace (or clear) the playing item while the note is being typed.
    const int mediaId = m_playingItem->id;
    const double pos = viewingPosition();

    // The note is optional, but Cancel means the entire add operation was
    // cancelled—not "add a bookmark with an empty note".
    bool accepted = false;
    const QString note = QInputDialog::getText(
        this, "북마크 추가",
        QStringLiteral("%1 위치에 메모 (선택):").arg(formatTime(pos)),
        QLineEdit::Normal, QString{}, &accepted);
    if (!accepted)
        return;

    const int id = m_db.addBookmark(mediaId, pos, note);
    if (id < 0)
    {
        statusBar()->showMessage("북마크 추가에 실패했습니다", 2500);
        return;
    }

    statusBar()->showMessage(
        QStringLiteral("북마크 추가: %1").arg(formatTime(pos)), 2500);

    // Only refresh the list if the playing item is the one being viewed.
    if (m_currentItem && m_currentItem->id == mediaId)
        refreshBookmarks();
}

// Double-click a bookmark → seek to its position. If the selected item is
// already playing we seek directly; otherwise we start it and arm a pending
// seek (reusing the same m_pendingResumePos mechanism the fileLoaded handler
// consumes) so the jump applies once the file is actually open.
void MainWindow::onBookmarkActivated(QListWidgetItem* item)
{
    if (!item || !m_currentItem.has_value())
        return;

    const double pos = item->data(Qt::UserRole + 1).toDouble();

    const int mediaId = m_currentItem->id;
    if (isLoadedItem(mediaId))
    {
        cancelAutoThumbnailJob(true);
        m_mpvWidget->seek(pos);
        return;
    }

    // Not the playing item — start it, then let the fileLoaded handler seek.
    const int row = m_playlistModel->rowForId(m_currentItem->id);
    if (row < 0)
        return;

    if (!m_loadingItem || m_loadingItem->id != mediaId)
        playItemAtRow(row);
    // playItemAtRow may have armed a resume seek; override it with the
    // bookmark position so we land on the bookmark, not the resume point.
    if (m_loadingItem && m_loadingItem->id == mediaId)
        m_pendingResumePos = pos;
}

void MainWindow::onRemoveBookmark()
{
    auto* item = m_bookmarkList ? m_bookmarkList->currentItem() : nullptr;
    if (!item || !m_db.isInitialized())
        return;

    const int id = item->data(Qt::UserRole).toInt();
    if (m_db.removeBookmark(id))
        refreshBookmarks();
}

// ============================================================
// QAction construction
//
//   Every QAction with a customisable shortcut is:
//     - given a stable objectName() used as its QSettings key
//     - given a default QKeySequence
//     - set to Qt::WindowShortcut — fires anywhere inside the main
//       window, but NOT when a modal dialog (Options, FileDialog, …)
//       is active, which is exactly what we want
//     - added to MainWindow via addAction() so shortcuts fire even
//       when the action isn't in any menu yet
//     - appended to m_shortcutActions for the Options dialog to edit
// ============================================================

void MainWindow::createActions()
{
    // Small helper to keep action creation uniform and tidy.
    auto make = [this](const QString&      id,
                       const QString&      text,
                       const QKeySequence& defSc,
                       auto                slot,
                       bool                customisable = true) -> QAction*
    {
        auto* a = new QAction(text, this);
        a->setObjectName(id);
        a->setShortcut(defSc);
        // Preserve the compile-time default before loadShortcuts() applies a
        // persisted override. OptionsDialog uses this immutable value for
        // "기본값 복원" instead of snapshotting the already-customized key.
        a->setProperty("defaultShortcut",
            defSc.toString(QKeySequence::PortableText));
        a->setShortcutContext(Qt::WindowShortcut);
        connect(a, &QAction::triggered, this, slot);
        addAction(a);                         // register on window
        if (customisable)
            m_shortcutActions.append(a);
        return a;
    };

    // ---- Playback ----
    m_actPlayPause = make(
        "playPause", "재생 / 일시정지",
        QKeySequence(Qt::Key_Space),
        [this]() { onPlayPauseRequested(); });

    m_actStop = make(
        "stop", "정지",
        QKeySequence(Qt::Key_MediaStop),
        &MainWindow::stopPlayback);

    m_actSeekBack = make(
        "seekBack", "뒤로 이동 (5초)",
        QKeySequence(Qt::Key_Left),
        &MainWindow::onSeekBack);

    m_actSeekForward = make(
        "seekForward", "앞으로 이동 (5초)",
        QKeySequence(Qt::Key_Right),
        &MainWindow::onSeekForward);

    m_actVolumeUp = make(
        "volumeUp", "볼륨 +5",
        QKeySequence(Qt::Key_Up),
        &MainWindow::onVolumeUp);

    m_actVolumeDown = make(
        "volumeDown", "볼륨 -5",
        QKeySequence(Qt::Key_Down),
        &MainWindow::onVolumeDown);

    m_actPrevious = make(
        "previous", "이전 트랙",
        QKeySequence(Qt::CTRL | Qt::Key_Left),
        &MainWindow::onPlayPrevious);

    m_actNext = make(
        "next", "다음 트랙",
        QKeySequence(Qt::CTRL | Qt::Key_Right),
        &MainWindow::onPlayNext);

    m_actToggleRepeat = make(
        "toggleRepeat", "반복 모드 전환",
        QKeySequence(Qt::Key_R),
        &MainWindow::onRepeatClicked);

    // ---- Playback speed (+/- step through the speed combo) ----
    m_actSpeedUp = make(
        "speedUp", "재생 속도 증가",
        QKeySequence(Qt::Key_Plus),
        &MainWindow::onSpeedUp);

    m_actSpeedDown = make(
        "speedDown", "재생 속도 감소",
        QKeySequence(Qt::Key_Minus),
        &MainWindow::onSpeedDown);

    // ---- Frame stepping ('.' forward, ',' back) ----
    m_actFrameStep = make(
        "frameStep", "다음 프레임",
        QKeySequence(Qt::Key_Period),
        &MainWindow::onFrameStep);

    m_actFrameBackStep = make(
        "frameBackStep", "이전 프레임",
        QKeySequence(Qt::Key_Comma),
        &MainWindow::onFrameBackStep);

    // ---- A-B repeat ('[' set A, ']' set B, '\' clear) ----
    m_actSetPointA = make(
        "setPointA", "구간 시작 A 설정",
        QKeySequence(Qt::Key_BracketLeft),
        &MainWindow::onSetPointA);

    m_actSetPointB = make(
        "setPointB", "구간 끝 B 설정",
        QKeySequence(Qt::Key_BracketRight),
        &MainWindow::onSetPointB);

    m_actClearAB = make(
        "clearAB", "A-B 구간 해제",
        QKeySequence(Qt::Key_Backslash),
        &MainWindow::onClearAB);

    m_actToggleFullscreen = make(
        "toggleFullscreen", "전체화면 전환",
        QKeySequence(Qt::Key_Return),
        &MainWindow::onToggleFullscreen);

    // Esc acts as "exit only" — no effect when we're already windowed,
    // so it doesn't interfere with anything else.
    m_actExitFullscreen = make(
        "exitFullscreen", "전체화면 종료",
        QKeySequence(Qt::Key_Escape),
        &MainWindow::onExitFullscreen);

    // ---- 항상 위 / 미니 플레이어 (checkable) ----
    // Ctrl+T / Ctrl+M avoid the in-use shortcut set. Both take a bool — the
    // QAction::triggered(bool) overload delivers the new checked state — so
    // the slots stay in sync with the menu automatically.
    m_actAlwaysOnTop = make(
        "alwaysOnTop", "항상 위",
        QKeySequence(Qt::CTRL | Qt::Key_T),
        &MainWindow::onToggleAlwaysOnTop);
    m_actAlwaysOnTop->setCheckable(true);

    m_actMiniPlayer = make(
        "miniPlayer", "미니 플레이어",
        QKeySequence(Qt::CTRL | Qt::Key_M),
        &MainWindow::onToggleMiniPlayer);
    m_actMiniPlayer->setCheckable(true);

    // ---- 사이드 패널 (라이브러리) 접기/펴기 ----
    m_actToggleSidePanel = make(
        "toggleSidePanel", "사이드 패널 표시",
        QKeySequence(Qt::CTRL | Qt::Key_L),
        &MainWindow::onToggleSidePanel);
    m_actToggleSidePanel->setCheckable(true);
    m_actToggleSidePanel->setChecked(m_sidePanelVisible);

    // ---- File / playlist ----
    m_actAddFiles = make(
        "addFiles", "파일 추가…",
        QKeySequence::Open,                    // Ctrl+O
        &MainWindow::onAddFiles);

    m_actAddFolder = make(
        "addFolder", "폴더 추가 (재귀)…",
        QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O),
        &MainWindow::onAddFolder);

    m_actRemoveSelected = make(
        "removeSelected", "선택 항목 삭제",
        QKeySequence(Qt::Key_Delete),
        &MainWindow::onRemoveSelected);

    // ---- Metadata / tools ----
    m_actSaveMeta = make(
        "saveMeta", "평가 / 메모 저장",
        QKeySequence::Save,                    // Ctrl+S
        &MainWindow::onSaveMetadata);

    m_actScreenshot = make(
        "screenshot", "썸네일 캡처",
        QKeySequence(Qt::Key_F9),
        &MainWindow::onTakeScreenshot);

    // Ctrl+B — add a bookmark at the current playback position. Ctrl+B is
    // unused by the existing shortcut set.
    m_actAddBookmark = make(
        "addBookmark", "북마크 추가",
        QKeySequence(Qt::CTRL | Qt::Key_B),
        &MainWindow::onAddBookmark);

    // ---- Video adjustments ----
    // Aspect ratio entries live in a QActionGroup built in setupMenuBar()
    // (they're radio-style menu items, not single-shot shortcuts), so
    // they're not created here. Rotate / zoom / deinterlace / reset get
    // shortcuts that avoid the in-use set: Ctrl+R rotate, Ctrl+= zoom in,
    // Ctrl+- zoom out, Ctrl+0 reset zoom.
    m_actRotate = make(
        "videoRotate", "90° 회전",
        QKeySequence(Qt::CTRL | Qt::Key_R),
        [this]() { m_mpvWidget->rotateStep();
                   QSettings().setValue("video/rotate", m_mpvWidget->rotate()); });

    m_actZoomIn = make(
        "videoZoomIn", "확대",
        QKeySequence(Qt::CTRL | Qt::Key_Equal),
        [this]() { m_mpvWidget->zoomIn(); });

    m_actZoomOut = make(
        "videoZoomOut", "축소",
        QKeySequence(Qt::CTRL | Qt::Key_Minus),
        [this]() { m_mpvWidget->zoomOut(); });

    m_actZoomReset = make(
        "videoZoomReset", "확대/축소 초기화",
        QKeySequence(Qt::CTRL | Qt::Key_0),
        [this]() { m_mpvWidget->setZoom(0.0);
                   m_mpvWidget->setPan(0.0, 0.0); });

    // Deinterlace — checkable toggle; reflected in the menu and persisted.
    m_actDeinterlace = make(
        "videoDeinterlace", "디인터레이스",
        QKeySequence(),                         // no default shortcut
        [this]() {
            const bool on = m_actDeinterlace->isChecked();
            m_mpvWidget->setDeinterlace(on);
            QSettings().setValue("video/deinterlace", on);
        });
    m_actDeinterlace->setCheckable(true);

    m_actResetVideoAdj = make(
        "videoReset", "영상 조정 초기화",
        QKeySequence(),                         // no default shortcut
        [this]() {
            m_mpvWidget->resetVideoAdjustments();
            // Reflect the reset back into the menu state + persistence.
            if (m_aspectGroup)
            {
                const auto acts = m_aspectGroup->actions();
                if (!acts.isEmpty())
                    acts.first()->setChecked(true);   // first = auto
            }
            if (m_actDeinterlace)
                m_actDeinterlace->setChecked(false);
            QSettings s;
            s.setValue("video/aspect", QString{});
            s.setValue("video/rotate", 0);
            s.setValue("video/deinterlace", false);
        });

    // ---- Application / dialogs ----
    m_actOptions = make(
        "options", "옵션…",
        QKeySequence(Qt::CTRL | Qt::Key_Comma),
        &MainWindow::onOptionsTriggered);

    // Quit intentionally non-customisable — standard platform shortcut.
    m_actQuit = make(
        "quit", "종료",
        QKeySequence::Quit,                    // Ctrl+Q
        [this]() { close(); },
        /*customisable*/ false);
}

// ============================================================
// Menu bar
// ============================================================

void MainWindow::setupMenuBar()
{
    auto* mb = menuBar();

    // --- 파일 ---
    auto* fileMenu = mb->addMenu("파일(&F)");
    fileMenu->addAction(m_actAddFiles);
    fileMenu->addAction(m_actAddFolder);
    fileMenu->addAction(m_actRemoveSelected);
    fileMenu->addSeparator();
    fileMenu->addAction(m_actQuit);

    // --- 재생 ---
    auto* playMenu = mb->addMenu("재생(&P)");
    playMenu->addAction(m_actPlayPause);
    playMenu->addAction(m_actStop);
    playMenu->addSeparator();
    playMenu->addAction(m_actSeekBack);
    playMenu->addAction(m_actSeekForward);
    playMenu->addAction(m_actFrameBackStep);
    playMenu->addAction(m_actFrameStep);
    playMenu->addSeparator();
    playMenu->addAction(m_actVolumeUp);
    playMenu->addAction(m_actVolumeDown);
    playMenu->addSeparator();
    playMenu->addAction(m_actSpeedDown);
    playMenu->addAction(m_actSpeedUp);
    playMenu->addSeparator();
    playMenu->addAction(m_actSetPointA);
    playMenu->addAction(m_actSetPointB);
    playMenu->addAction(m_actClearAB);
    playMenu->addSeparator();
    playMenu->addAction(m_actPrevious);
    playMenu->addAction(m_actNext);
    playMenu->addSeparator();
    playMenu->addAction(m_actToggleRepeat);
    playMenu->addAction(m_actToggleFullscreen);
    playMenu->addSeparator();
    playMenu->addAction(m_actAddBookmark);

    // --- 영상 ---
    // Video adjustments: aspect override, rotate, zoom/pan, deinterlace.
    // These are mpv runtime properties independent of the upscale chain.
    auto* videoMenu = mb->addMenu("영상(&V)");

    // 화면비 — radio-style submenu. Each entry stores its mpv ratio string
    // in QAction::data(); the empty string means auto. The group is
    // exclusive so exactly one stays checked.
    auto* aspectMenu = videoMenu->addMenu("화면비");
    m_aspectGroup = new QActionGroup(this);
    m_aspectGroup->setExclusive(true);

    struct AspectEntry { const char* label; const char* ratio; };
    static const AspectEntry kAspects[] = {
        { "자동",     ""        },
        { "16:9",     "16:9"    },
        { "4:3",      "4:3"     },
        { "1.85:1",   "1.85:1"  },
        { "2.35:1",   "2.35:1"  },
    };
    const QString savedAspect = QSettings().value("video/aspect").toString();
    for (const auto& e : kAspects)
    {
        auto* a = new QAction(QString::fromUtf8(e.label), this);
        a->setCheckable(true);
        a->setData(QString::fromUtf8(e.ratio));
        m_aspectGroup->addAction(a);
        aspectMenu->addAction(a);
        if (QString::fromUtf8(e.ratio) == savedAspect)
            a->setChecked(true);
    }
    // Fall back to "자동" if nothing matched the saved value.
    if (!m_aspectGroup->checkedAction()
        && !m_aspectGroup->actions().isEmpty())
        m_aspectGroup->actions().first()->setChecked(true);

    connect(m_aspectGroup, &QActionGroup::triggered, this,
            [this](QAction* a) {
                const QString ratio = a->data().toString();
                m_mpvWidget->setAspectOverride(ratio);
                QSettings().setValue("video/aspect", ratio);
            });

    videoMenu->addAction(m_actRotate);
    videoMenu->addSeparator();
    videoMenu->addAction(m_actZoomIn);
    videoMenu->addAction(m_actZoomOut);
    videoMenu->addAction(m_actZoomReset);
    videoMenu->addSeparator();
    // Reflect the persisted deinterlace state in the checkable menu item.
    m_actDeinterlace->setChecked(
        QSettings().value("video/deinterlace", false).toBool());
    videoMenu->addAction(m_actDeinterlace);
    videoMenu->addSeparator();
    videoMenu->addAction(m_actResetVideoAdj);

    // --- 보기 ---
    // Window-presentation toggles. Always-on-top and mini player are
    // checkable so the menu reflects current state; fullscreen lives in
    // 재생 for historical reasons but is echoed here for discoverability.
    auto* viewMenu = mb->addMenu("보기(&W)");
    viewMenu->addAction(m_actToggleSidePanel);
    viewMenu->addSeparator();
    viewMenu->addAction(m_actAlwaysOnTop);
    viewMenu->addAction(m_actMiniPlayer);

    // --- 도구 ---
    auto* toolsMenu = mb->addMenu("도구(&T)");
    toolsMenu->addAction(m_actSaveMeta);
    toolsMenu->addAction(m_actScreenshot);
    toolsMenu->addSeparator();
    toolsMenu->addAction(m_actOptions);
}

// ============================================================
// Re-apply persisted video adjustments after a file loads
// ============================================================

void MainWindow::applyVideoAdjustments()
{
    QSettings s;
    m_mpvWidget->setAspectOverride(s.value("video/aspect").toString());
    m_mpvWidget->setRotate(s.value("video/rotate", 0).toInt());
    m_mpvWidget->setDeinterlace(s.value("video/deinterlace", false).toBool());
}

// ============================================================
// Shortcut persistence  (QSettings — uses CustomMedia / VideoPlayer)
// ============================================================

void MainWindow::loadShortcuts()
{
    QSettings s;
    s.beginGroup("shortcuts");

    // A newly introduced default must not shadow a saved binding.
    QSet<QString> used;
    QStringList conflicts;
    if (!m_actQuit->shortcut().isEmpty())
        used.insert(m_actQuit->shortcut().toString(QKeySequence::PortableText));
    for (const bool saved : {true, false})
    {
        for (QAction* action : m_shortcutActions)
        {
            const QString id = action->objectName();
            if (id.isEmpty() || s.contains(id) != saved)
                continue;
            const auto seq = saved
                ? QKeySequence::fromString(s.value(id).toString(), QKeySequence::PortableText)
                : action->shortcut();
            const QString key = seq.toString(QKeySequence::PortableText);
            if (!key.isEmpty() && used.contains(key))
            {
                conflicts << QStringLiteral("%1 (%2)").arg(action->text(), key);
                action->setShortcut(QKeySequence());
                s.setValue(id, QStringLiteral(""));
                continue;
            }
            action->setShortcut(seq);
            if (!key.isEmpty())
                used.insert(key);
        }
    }
    s.endGroup();
    if (!conflicts.isEmpty())
        QTimer::singleShot(0, this, [this, conflicts] {
            statusBar()->showMessage(
                QStringLiteral("중복된 단축키를 해제했습니다. 옵션에서 다시 지정하세요.  %1")
                    .arg(conflicts.join(QStringLiteral(", "))), 12000);
        });
}

void MainWindow::saveShortcuts()
{
    QSettings s;
    s.beginGroup("shortcuts");

    for (QAction* a : m_shortcutActions)
    {
        const QString id = a->objectName();
        if (id.isEmpty())
            continue;

        s.setValue(id, a->shortcut().toString(QKeySequence::PortableText));
    }

    s.endGroup();
}

// ============================================================
// Slot — relative seek (arrow-key shortcuts)
// ============================================================

void MainWindow::onSeekBack()
{
    if (m_mpvWidget && m_currentItem.has_value())
        m_mpvWidget->seekRelative(-5.0);
}

void MainWindow::onSeekForward()
{
    if (m_mpvWidget && m_currentItem.has_value())
        m_mpvWidget->seekRelative(+5.0);
}

void MainWindow::onVolumeUp()
{
    // Route through the slider — its valueChanged already drives mpv +
    // QSettings persistence + the mute icon, and the thumb tracks the
    // keyboard adjustment for free.
    m_volumeSlider->setValue(qBound(0, m_volumeSlider->value() + 5, 100));
}

void MainWindow::onVolumeDown()
{
    m_volumeSlider->setValue(qBound(0, m_volumeSlider->value() - 5, 100));
}

// ============================================================
// Slot — options dialog
// ============================================================

void MainWindow::onOptionsTriggered()
{
    OptionsDialog dlg(m_shortcutActions, this);

    // Seed the dialog from the currently-active NIS sharpness so the
    // slider shows the user's last choice rather than the default.
    dlg.setNisSharpness(m_mpvWidget->nisSharpness());

    // Seed the "이어보기" checkbox from the current option state.
    dlg.setResumeEnabled(m_resumeEnabled);

    // Seed the playlist view-mode combo from the current mode.
    dlg.setPlaylistGridMode(m_playlistGridMode);

    // Seed the side panel placement combo.
    dlg.setSidePanelOnRight(m_sidePanelOnRight);

    // Seed the 오디오 controls from the live mpv-widget state.
    dlg.setAudioNormalize(m_mpvWidget->audioNormalize());
    dlg.setBassGain(m_mpvWidget->bassGain());
    dlg.setTrebleGain(m_mpvWidget->trebleGain());
    dlg.setPreampGain(m_mpvWidget->preampGain());

    // Seed the 테마 controls from the current ThemeManager state.
    // Combo order: 0 = Dark, 1 = Light, 2 = Auto.
    dlg.setThemeMode(ThemeManager::theme() == ThemeManager::Theme::Light ? 1
                   : ThemeManager::theme() == ThemeManager::Theme::Auto  ? 2
                                                                         : 0);
    dlg.setAccentColor(ThemeManager::accent());

    if (dlg.exec() == QDialog::Accepted)
    {
        // Dialog has already applied the new shortcuts to the QActions.
        // Persist them so they survive restart.
        saveShortcuts();

        // Pull general-tab values out of the dialog and apply +
        // persist. setNisSharpness re-applies the profile immediately
        // when NIS is the active mode; otherwise it just stores the
        // value for the next time NIS is selected.
        const double sharp = dlg.nisSharpness();
        m_mpvWidget->setNisSharpness(sharp);
        QSettings().setValue("playback/nisSharpness", sharp);

        // "이어보기" option — apply to live state and persist.
        m_resumeEnabled = dlg.resumeEnabled();
        QSettings().setValue("playback/resumeEnabled", m_resumeEnabled);

        // Playlist view mode — persist as "list"/"grid" and apply live so
        // the change takes effect without a restart.
        const bool grid = dlg.playlistGridMode();
        QSettings().setValue("ui/playlistView", grid ? "grid" : "list");
        applyPlaylistViewMode(grid);

        // Side panel placement — persist and reorder the splitter live.
        const bool onRight = dlg.sidePanelOnRight();
        QSettings().setValue("ui/sidePanelPosition", onRight ? "right" : "left");
        applySidePanelPosition(onRight);

        // 오디오 — push into the mpv widget (rebuilds the "af" chain) and
        // persist each knob so it survives restart.
        {
            QSettings s;
            const bool normalize = dlg.audioNormalize();
            const int  bass      = dlg.bassGain();
            const int  treble    = dlg.trebleGain();
            const int  preamp    = dlg.preampGain();

            m_mpvWidget->setAudioNormalize(normalize);
            m_mpvWidget->setBassGain(bass);
            m_mpvWidget->setTrebleGain(treble);
            m_mpvWidget->setPreampGain(preamp);

            s.setValue("audio/normalize", normalize);
            s.setValue("audio/bass",      bass);
            s.setValue("audio/treble",    treble);
            s.setValue("audio/preamp",    preamp);
        }

        // 테마 — push the chosen mode + accent into ThemeManager (which
        // persists + re-applies the tokenized stylesheet/palette), then
        // recolour the code-drawn icons so they match live without a
        // restart.
        const ThemeManager::Theme tm =
            dlg.themeMode() == 1 ? ThemeManager::Theme::Light
          : dlg.themeMode() == 2 ? ThemeManager::Theme::Auto
                                 : ThemeManager::Theme::Dark;
        ThemeManager::setTheme(tm);
        ThemeManager::setAccent(dlg.accentColor());
        refreshIcons();

        statusBar()->showMessage("옵션이 저장되었습니다", 4000);
    }
}

// ============================================================
// Slot — video-only fullscreen toggle
//
//   "전체화면" here means the VIDEO fills the screen — not the whole
//   application window.  We achieve that by hiding every sibling of
//   m_mpvWidget (left panel, controls bar, menu bar, status bar) and
//   then calling showFullScreen() on the main window.  The right
//   panel's QVBoxLayout gives all remaining space to m_mpvWidget
//   (stretch 1 + Expanding size policy), so it fills the screen.
//
//   Exit: Enter (toggle) or Esc (exit-only).
// ============================================================

void MainWindow::onToggleFullscreen()
{
    if (isFullScreen())
    {
        onExitFullscreen();
        return;
    }

    // Mini and fullscreen are mutually exclusive — leave mini first so its
    // panel/geometry restore runs before fullscreen takes over the window.
    if (m_miniMode)
        onToggleMiniPlayer(false);

    m_savedGeometry = saveGeometry();

    if (m_leftPanel) m_leftPanel->setVisible(false);
    menuBar()->setVisible(false);
    statusBar()->setVisible(false);

    // Detach controls bar from the right-panel layout so it can float
    // as a transparent overlay on top of the video.
    if (m_controlsBar && m_rightPanel)
    {
        m_rightPanel->layout()->removeWidget(m_controlsBar);
        m_controlsBar->setParent(this);
        m_controlsBar->hide();
    }

    // Refresh the OSD title text and keep it hidden initially — it appears
    // together with the controls bar on the first mouse move (see eventFilter).
    updateFsTitle();
    if (m_fsTitleLabel) m_fsTitleLabel->hide();

    showFullScreen();
    updateSidePanelButton();   // hidden/disabled while fullscreen

    // Position the floating overlays now that the window has full-screen geometry.
    positionFsControlsBar();
    positionFsTitle();

    // Mouse-move auto-show/hide is handled by the app-wide event filter
    // installed once in the constructor; nothing to install here.
}

void MainWindow::onExitFullscreen()
{
    if (!isFullScreen())
        return;

    // Leave the app-wide event filter installed — it also drives wheel
    // routing in windowed mode. Just stop the OSD idle timer.
    m_fsHideTimer->stop();

    // Title OSD is fullscreen-only — hide it as we leave.
    if (m_fsTitleLabel) m_fsTitleLabel->hide();

    // Re-attach controls bar to the right panel layout.
    if (m_controlsBar && m_rightPanel)
    {
        auto* vbl = qobject_cast<QVBoxLayout*>(m_rightPanel->layout());
        if (vbl) vbl->addWidget(m_controlsBar);
        m_controlsBar->show();
    }

    showNormal();
    if (!m_savedGeometry.isEmpty())
        restoreGeometry(m_savedGeometry);

    // Restore the side panel to the user's collapse choice, not
    // unconditionally visible.
    updateSidePanelVisibility();
    menuBar()->setVisible(true);
    statusBar()->setVisible(true);
}

// ============================================================
// Slot — 항상 위 (always-on-top)
//   Set/clear Qt::WindowStaysOnTopHint. On Windows changing a window flag
//   detaches the native window, so the window must be re-shown for the new
//   flag to take effect — without the show() the change silently no-ops.
//   We preserve normal/maximized state across the re-show.
// ============================================================

void MainWindow::onToggleAlwaysOnTop(bool on)
{
    m_alwaysOnTop = on;

    // Keep the checkable action in sync (covers programmatic calls, e.g.
    // mini mode forcing this on, where the trigger didn't come from the UI).
    if (m_actAlwaysOnTop && m_actAlwaysOnTop->isChecked() != on)
    {
        QSignalBlocker block(m_actAlwaysOnTop);
        m_actAlwaysOnTop->setChecked(on);
    }

    setWindowFlag(Qt::WindowStaysOnTopHint, on);
    show();   // Windows requires a re-show after changing window flags.

    // Persist the standalone preference. Don't persist while mini mode owns
    // the on-top state, otherwise leaving mini could overwrite the user's
    // real choice with mini's forced value.
    if (!m_miniMode)
        QSettings().setValue("ui/alwaysOnTop", on);
}

// ============================================================
// Slot — 미니 플레이어 (compact PiP mode)
//   Hide the left panel + menu/status bars, shrink to a small framed window,
//   force always-on-top. Stays a NORMAL resizable window (not fullscreen).
//   Mutually exclusive with fullscreen: entering exits fullscreen first.
//   Leaving restores panels, geometry, and the user's pre-mini on-top state.
// ============================================================

void MainWindow::onToggleMiniPlayer(bool on)
{
    if (on == m_miniMode)
        return;   // already in the requested state

    if (on)
    {
        // Mini and fullscreen are mutually exclusive — drop fullscreen first.
        if (isFullScreen())
            onExitFullscreen();

        m_preMiniGeometry = saveGeometry();
        m_preMiniMinimum = minimumSize();
        m_preMiniVideoMinimum = m_mpvWidget->minimumSize();
        m_preMiniOnTop    = m_alwaysOnTop;
        m_miniMode        = true;

        updateSidePanelVisibility();   // hidden while mini (m_miniMode set)
        menuBar()->setVisible(false);
        statusBar()->setVisible(false);
        // Keep transport, mute, wheel volume and the seek bar.
        m_volumeSlider->hide();
        m_mpvWidget->setMinimumSize(240, 135);
        setMinimumSize(360, 240);

        // Force always-on-top while mini. Pass true so the action + flag sync;
        // m_miniMode is already set so this won't clobber the persisted pref.
        onToggleAlwaysOnTop(true);

        // Shrink to a small 16:9-ish window in the bottom-right corner of the
        // screen the window currently sits on.
        showNormal();   // ensure we're not maximized before resizing
        layout()->activate();
        resize(480, 300);
        if (auto* scr = screen())
        {
            const QRect avail = scr->availableGeometry();
            const QSize frame = frameGeometry().size();
            constexpr int margin = 16;
            move(qMax(avail.left(), avail.right() + 1 - frame.width() - margin),
                 qMax(avail.top(), avail.bottom() + 1 - frame.height() - margin));
        }
    }
    else
    {
        m_miniMode = false;

        m_volumeSlider->show();
        m_mpvWidget->setMinimumSize(m_preMiniVideoMinimum);
        setMinimumSize(m_preMiniMinimum);

        updateSidePanelVisibility();   // back to the user's collapse choice
        menuBar()->setVisible(true);
        statusBar()->setVisible(true);

        // Restore on-top to whatever it was before mini (so we don't strand
        // the window on-top if the user hadn't asked for "항상 위").
        onToggleAlwaysOnTop(m_preMiniOnTop);

        showNormal();
        if (!m_preMiniGeometry.isEmpty())
            restoreGeometry(m_preMiniGeometry);
    }

    // Sync the checkable action (covers shortcut/programmatic toggles).
    if (m_actMiniPlayer && m_actMiniPlayer->isChecked() != on)
    {
        QSignalBlocker block(m_actMiniPlayer);
        m_actMiniPlayer->setChecked(on);
    }
}

// ============================================================
// Side panel (library) — collapse / expand + left/right placement
//
//   The panel lives in m_mainSplitter next to the player. Collapsing just
//   hides it; QSplitter drops its handle, gives the space to the player
//   and remembers the panel width for when it comes back.
//   Fullscreen and mini mode hide the panel on their own, so they call
//   updateSidePanelVisibility() on exit to return to the user's choice
//   (m_sidePanelVisible) instead of forcing the panel visible.
// ============================================================

void MainWindow::onToggleSidePanel(bool visible)
{
    // Fullscreen / mini own the panel visibility; ignore the toggle there
    // (the action and button are disabled, this only guards programmatic
    // calls) and keep the action in sync with the real state.
    if (isFullScreen() || m_miniMode)
        visible = m_sidePanelVisible;
    else if (visible != m_sidePanelVisible)
    {
        m_sidePanelVisible = visible;
        QSettings().setValue("ui/sidePanelVisible", visible);
    }

    if (m_actToggleSidePanel && m_actToggleSidePanel->isChecked() != visible)
    {
        QSignalBlocker block(m_actToggleSidePanel);
        m_actToggleSidePanel->setChecked(visible);
    }

    updateSidePanelVisibility();
}

void MainWindow::updateSidePanelVisibility()
{
    if (m_leftPanel)
    {
        const bool show = m_sidePanelVisible && !m_miniMode && !isFullScreen();
        // Hiding a panel that holds keyboard focus (e.g. the search field)
        // would strand focus — hand it back to the window so the playback
        // shortcuts keep working.
        if (!show && m_leftPanel->isAncestorOf(QApplication::focusWidget()))
            setFocus(Qt::OtherFocusReason);
        m_leftPanel->setVisible(show);
    }
    updateSidePanelButton();
}

void MainWindow::applySidePanelPosition(bool onRight)
{
    m_sidePanelOnRight = onRight;

    if (m_mainSplitter && m_leftPanel && m_playerContainer)
    {
        // Move whichever widget belongs first to index 0. Each widget keeps
        // its splitter size and stretch factor, so the panel width survives
        // the swap (also while the panel is collapsed).
        QWidget* first = onRight ? m_playerContainer : m_leftPanel;
        if (m_mainSplitter->indexOf(first) != 0)
            m_mainSplitter->insertWidget(0, first);
    }

    // Keep the edge strip on the player's side that faces the panel.
    if (m_playerContainer && m_sidePanelButton)
    {
        if (auto* row = qobject_cast<QHBoxLayout*>(m_playerContainer->layout()))
        {
            row->removeWidget(m_sidePanelButton);
            if (onRight)
                row->addWidget(m_sidePanelButton);
            else
                row->insertWidget(0, m_sidePanelButton);
        }
    }

    updateSidePanelButton();
}

void MainWindow::updateSidePanelButton()
{
    if (!m_sidePanelButton)
        return;

    const bool shown = m_sidePanelVisible;
    // Arrow points the way the panel moves: toward its edge to collapse,
    // away from it to expand.
    const bool pointLeft = (shown != m_sidePanelOnRight);
    m_sidePanelButton->setIcon(Icons::icon(
        pointLeft ? Icons::ChevronLeft : Icons::ChevronRight,
        ThemeManager::iconMuted(), 18));

    QString tip = shown ? QStringLiteral("사이드 패널 접기")
                        : QStringLiteral("사이드 패널 펴기");
    if (m_actToggleSidePanel && !m_actToggleSidePanel->shortcut().isEmpty())
        tip += QStringLiteral(" (%1)").arg(
            m_actToggleSidePanel->shortcut().toString(QKeySequence::NativeText));
    m_sidePanelButton->setToolTip(tip);
    m_sidePanelButton->setAccessibleName(tip);

    // Fullscreen / mini hide the panel themselves — drop the edge strip
    // there (no stray bar beside the video) and disable the action.
    const bool enabled = !m_miniMode && !isFullScreen();
    m_sidePanelButton->setVisible(enabled);
    if (m_actToggleSidePanel)
        m_actToggleSidePanel->setEnabled(enabled);
}

// ============================================================
// Slot — repeat mode cycling
// ============================================================

void MainWindow::onRepeatClicked()
{
    switch (m_repeatMode)
    {
    case RepeatMode::None: m_repeatMode = RepeatMode::One; break;
    case RepeatMode::One:  m_repeatMode = RepeatMode::All; break;
    case RepeatMode::All:  m_repeatMode = RepeatMode::None; break;
    }
    updateRepeatButton();
}

void MainWindow::updateRepeatButton()
{
    const QColor off = ThemeManager::iconColor();
    const QColor on  = ThemeManager::accent();   // accent — active repeat

    switch (m_repeatMode)
    {
    case RepeatMode::None:
        m_repeatButton->setIcon(Icons::icon(Icons::Repeat, off, 22));
        m_repeatButton->setText("반복 없음");
        m_repeatButton->setToolTip("반복: 없음 (클릭 → 1편)");
        break;
    case RepeatMode::One:
        m_repeatButton->setIcon(Icons::icon(Icons::RepeatOne, on, 22));
        m_repeatButton->setText("한 편 반복");
        m_repeatButton->setToolTip("반복: 1편 (클릭 → 전체)");
        break;
    case RepeatMode::All:
        m_repeatButton->setIcon(Icons::icon(Icons::Repeat, on, 22));
        m_repeatButton->setText("전체 반복");
        m_repeatButton->setToolTip("반복: 전체 (클릭 → 없음)");
        break;
    }
}

// ============================================================
// Slots — playback speed
// ============================================================

void MainWindow::onSpeedChanged(int comboIndex)
{
    if (comboIndex < 0 || comboIndex >= static_cast<int>(kSpeedSteps.size()))
        return;
    const double speed = kSpeedSteps[comboIndex];
    m_mpvWidget->setSpeed(speed);
    QSettings().setValue("playback/speed", speed);
    statusBar()->showMessage(
        QStringLiteral("재생 속도: %1×").arg(speed), 2000);
}

void MainWindow::onSpeedUp()
{
    const int next = std::min(m_speedCombo->currentIndex() + 1,
                              static_cast<int>(kSpeedSteps.size()) - 1);
    m_speedCombo->setCurrentIndex(next);   // fires onSpeedChanged
}

void MainWindow::onSpeedDown()
{
    const int prev = std::max(m_speedCombo->currentIndex() - 1, 0);
    m_speedCombo->setCurrentIndex(prev);   // fires onSpeedChanged
}

// ============================================================
// Slots — A-B repeat
//
//   Mark A, then B; while both are armed (and B > A by a safe margin)
//   onPositionChanged loops playback back to A. Points are transient —
//   cleared on Clear, never persisted across launches.
// ============================================================

void MainWindow::onSetPointA()
{
    if (!m_mpvWidget->hasFile())
        return;
    m_pointA = m_mpvWidget->position();
    // If B is now at/behind A the loop would be degenerate — drop it so
    // the user re-marks the end after moving A forward.
    if (m_pointB.has_value() && *m_pointB <= *m_pointA + 0.2)
        m_pointB.reset();
    updateABButtons();
    statusBar()->showMessage(
        QStringLiteral("구간 시작 A: %1").arg(formatTime(*m_pointA)), 2500);
}

void MainWindow::onSetPointB()
{
    if (!m_mpvWidget->hasFile())
        return;
    const double pos = m_mpvWidget->position();
    // Guard against a too-tight loop (B must lead A by >0.2s).
    if (m_pointA.has_value() && pos <= *m_pointA + 0.2)
    {
        statusBar()->showMessage(
            "B 지점은 A 지점보다 충분히 뒤여야 합니다 (0.2초 이상)", 3000);
        return;
    }
    m_pointB = pos;
    updateABButtons();
    statusBar()->showMessage(
        QStringLiteral("구간 끝 B: %1").arg(formatTime(*m_pointB)), 2500);
}

void MainWindow::onClearAB()
{
    m_pointA.reset();
    m_pointB.reset();
    updateABButtons();
    statusBar()->showMessage("A-B 구간 해제됨", 2000);
}

void MainWindow::updateABButtons()
{
    const QColor off = ThemeManager::iconColor();
    const QColor on  = ThemeManager::accent();   // accent — point armed

    m_abAButton->setIcon(
        Icons::icon(Icons::Flag, m_pointA.has_value() ? on : off, 20));
    m_abBButton->setIcon(
        Icons::icon(Icons::Flag, m_pointB.has_value() ? on : off, 20));
}

// ============================================================
// Re-colour every code-drawn icon from the current theme.
//
//   Called after a live theme/accent change (OptionsDialog → OK). The
//   stylesheet itself is re-applied by ThemeManager; this handles the
//   QIcons we render in code, which the stylesheet can't touch. Buttons
//   with a fixed semantic colour (accent fills, danger) use the matching
//   ThemeManager accessor so they stay correct on both themes. The
//   dynamic-state icons (volume level, repeat, A-B, play/pause) are
//   re-rendered through their existing updaters so they reflect BOTH the
//   live state and the new theme.
// ============================================================
void MainWindow::refreshIcons()
{
    const QColor normal = ThemeManager::iconColor();

    // Search edit's leading search glyph — clear + re-add the action.
    if (m_searchEdit)
    {
        const auto acts = m_searchEdit->actions();
        for (QAction* a : acts)
            m_searchEdit->removeAction(a);
        m_searchEdit->addAction(
            Icons::icon(Icons::Search, ThemeManager::iconMuted(), 18),
            QLineEdit::LeadingPosition);
    }

    // ---- Static transport / toolbar icons ----
    if (m_addButton)        m_addButton->setIcon(Icons::icon(Icons::Add, normal, 20));
    if (m_addFolderButton)  m_addFolderButton->setIcon(Icons::icon(Icons::FolderOpen, normal, 20));
    if (m_removeButton)     m_removeButton->setIcon(Icons::icon(Icons::Delete, ThemeManager::danger(), 20));
    if (m_clearPlaylistButton)
        m_clearPlaylistButton->setIcon(Icons::icon(Icons::Delete, ThemeManager::danger(), 18));

    if (m_importThumbButton) m_importThumbButton->setIcon(Icons::icon(Icons::Image, normal, 18));
    if (m_autoThumbButton)   m_autoThumbButton->setIcon(Icons::icon(Icons::AutoFixHigh, normal, 18));
    if (m_saveButton)        m_saveButton->setIcon(Icons::icon(Icons::Save, ThemeManager::onAccent(), 18));
    if (m_addBookmarkButton) m_addBookmarkButton->setIcon(Icons::icon(Icons::BookmarkAdd, normal, 20));
    if (m_removeBookmarkButton) m_removeBookmarkButton->setIcon(Icons::icon(Icons::Delete, ThemeManager::danger(), 20));
    if (m_detailsToggleButton)
        m_detailsToggleButton->setIcon(Icons::icon(
            m_detailsToggleButton->isChecked()
                ? Icons::ExpandLess : Icons::ExpandMore,
            ThemeManager::iconMuted(), 20));

    if (m_prevButton)       m_prevButton->setIcon(Icons::icon(Icons::SkipPrevious, normal, 24));
    if (m_frameBackButton)  m_frameBackButton->setIcon(Icons::icon(Icons::NavigateBefore, normal, 22));
    if (m_frameFwdButton)   m_frameFwdButton->setIcon(Icons::icon(Icons::NavigateNext, normal, 22));
    if (m_stopButton)       m_stopButton->setIcon(Icons::icon(Icons::Stop, normal, 24));
    if (m_nextButton)       m_nextButton->setIcon(Icons::icon(Icons::SkipNext, normal, 24));
    if (m_abClearButton)    m_abClearButton->setIcon(Icons::icon(Icons::Remove, normal, 20));
    if (m_screenshotButton) m_screenshotButton->setIcon(Icons::icon(Icons::PhotoCamera, normal, 22));
    if (m_moreButton)       m_moreButton->setIcon(Icons::icon(Icons::MoreHoriz, normal, 24));
    updateSidePanelButton();

    // Grid placeholders are drawn from the active QPalette, so invalidate
    // cached pixmaps whenever the theme changes.
    if (m_playlistModel)
        m_playlistModel->clearThumbnailCache();

    // ---- Volume icon — depends on the current level ----
    if (m_volumeButton && m_volumeSlider)
    {
        const int v = m_volumeSlider->value();
        const char16_t g = (v == 0) ? Icons::VolumeOff
                         : (v < 50) ? Icons::VolumeDown
                                    : Icons::VolumeUp;
        m_volumeButton->setIcon(Icons::icon(g, normal, 18));
    }

    // ---- Dynamic-state icons — re-render via their updaters ----
    updateRepeatButton();
    updateABButtons();
    if (m_mpvWidget)
        onPauseStateChanged(m_mpvWidget->isPaused());
}

// ============================================================
// Slots — frame stepping
//
//   Step one frame at a time; mpv pauses automatically. No-op when no
//   file is loaded so the keys don't misfire on an empty player.
// ============================================================

void MainWindow::onFrameStep()
{
    if (m_mpvWidget->hasFile())
        m_mpvWidget->frameStep();
}

void MainWindow::onFrameBackStep()
{
    if (m_mpvWidget->hasFile())
        m_mpvWidget->frameBackStep();
}

// ============================================================
// Slots — playback navigation
// ============================================================

void MainWindow::onPlayPauseRequested()
{
    // If mpv has a file loaded, behave like a plain play/pause toggle.
    // If it doesn't, Space (or the play button) shouldn't be a no-op —
    // start playback of whatever is currently selected in the playlist.
    // This covers two real cases:
    //
    //   1. Right after app startup, when we restored the last-played
    //      entry's *selection* without auto-playing it. Without this
    //      branch the user has to double-click to start, even though
    //      the row is already highlighted.
    //
    //   2. After the Stop button — mpv unloads the file but the
    //      playlist selection is still pointing at the same row.
    //
    // We prefer rowForId(m_currentItem->id) over currentPlaylistRow()
    // because filters or sorting could have shifted indices between
    // selection and now.
    if (m_mpvWidget->hasFile())
    {
        m_mpvWidget->togglePause();
        return;
    }

    int row = -1;
    if (m_currentItem.has_value())
        row = m_playlistModel->rowForId(m_currentItem->id);
    if (row < 0)
        row = currentPlaylistRow();

    if (row >= 0)
        playItemAtRow(row);
}

void MainWindow::onPlayPrevious()
{
    const int row = currentPlayingRow();
    if (row > 0)
    {
        playItemAtRow(row - 1);
    }
}

void MainWindow::onPlayNext()
{
    const int row  = currentPlayingRow();
    const int last = m_playlistModel->rowCount() - 1;
    if (last < 0)
        return;

    if (row < last)
    {
        playItemAtRow(row + 1);
    }
    else if (m_repeatMode == RepeatMode::All)
    {
        // 전체 반복 — 마지막 곡에서 처음으로 돌아감
        playItemAtRow(0);
    }
}

// ============================================================
// Slots — MPV event handlers
// ============================================================

bool MainWindow::isLoadedItem(int mediaId) const
{
    return m_playingItem && m_playingItem->id == mediaId
        && m_mpvWidget->hasFile()
        && sameLocalPath(m_playingItem->filePath, m_mpvWidget->currentFilePath());
}

double MainWindow::viewingPosition() const
{
    if (m_capturePosition && m_playingItem
        && m_capturePosition->mediaId == m_playingItem->id)
        return m_capturePosition->seconds;
    return m_mpvWidget->position();
}

void MainWindow::clearPlaybackState(bool keepLoop)
{
    cancelAutoThumbnailJob(false);
    m_capturePosition.reset();
    m_loadingItem.reset();
    m_playingItem.reset();
    m_pendingResumePos = 0.0;
    if (!keepLoop)
    {
        m_pointA.reset();
        m_pointB.reset();
        updateABButtons();
    }
    m_playlistModel->setPlaybackState(0, -1.0);
    m_userSeeking = false;
    onDurationChanged(0.0);
    onPauseStateChanged(true);
    updateFsTitle();
    refreshSeekPreviewSheet();
    if (m_seekPreview)
        m_seekPreview->hide();
}

void MainWindow::stopPlayback()
{
    saveCurrentResumePos();
    m_mpvWidget->stop();
    clearPlaybackState();
}

void MainWindow::requestPlayback(QString path, std::optional<MediaItem> item,
                                 double resumeAt)
{
    const bool sameItem = item && m_playingItem && item->id == m_playingItem->id;
    clearPlaybackState(sameItem);
    m_loadingItem = std::move(item);  // absent for direct playback without a DB
    m_pendingResumePos = resumeAt;
    if (!m_mpvWidget->loadFile(path))
    {
        m_mpvWidget->stop();
        onFileFailed(tr("파일 열기 요청 실패"));
    }
}

void MainWindow::onFileLoaded(const QString& path)
{
    // Only the latest mpv entry can reach this slot. Selection may already
    // have changed while the file was opening.
    if (m_loadingItem && !path.isEmpty() && !sameLocalPath(m_loadingItem->filePath, path))
    {
        m_mpvWidget->stop();
        onFileFailed(tr("요청한 파일과 재생 파일이 다릅니다"));
        return;
    }
    m_playingItem = std::exchange(m_loadingItem, std::nullopt);
    if (m_playingItem)
    {
        m_playlistModel->setPlaybackState(m_playingItem->id, 0.0);
        QSettings().setValue("playback/lastPlayedId", m_playingItem->id);
    }
    updateFsTitle();
    refreshSeekPreviewSheet();
    applyVideoAdjustments();
    const double seekTo = std::exchange(m_pendingResumePos, 0.0);
    if (seekTo > 0.0)
        m_mpvWidget->seek(seekTo);
    if (m_pendingAutoThumbnailId)
        m_autoThumbnailTimer->start(100);
}

void MainWindow::onFileFailed(const QString& reason)
{
    clearPlaybackState();
    statusBar()->showMessage(tr("영상 재생 실패 (%1)").arg(reason), 6000);
}

void MainWindow::onPositionChanged(double seconds)
{
    if (m_capturePosition && !m_indexSheetJob
        && std::abs(seconds - m_capturePosition->seconds) < 0.25)
        m_capturePosition.reset();

    // A-B repeat: once both endpoints are armed, loop back to A whenever
    // playback reaches B or somehow lands before A. Done before the
    // slider update so the handle doesn't visibly overshoot past B.
    // Skipped while the user is actively dragging the seek slider.
    if (!m_userSeeking && !m_capturePosition
        && m_pointA.has_value() && m_pointB.has_value()
        && *m_pointB > *m_pointA + 0.2
        && (seconds >= *m_pointB || seconds < *m_pointA))
    {
        m_mpvWidget->seek(*m_pointA);
        return;   // next positionChanged (post-seek) refreshes the UI
    }

    if (!m_userSeeking)
        m_seekSlider->setValue(static_cast<int>(seconds));

    m_timeLabel->setText(formatTime(seconds) + " / " + formatTime(m_duration));
    if (m_playingItem.has_value() && m_duration > 0.0)
        m_playlistModel->setPlaybackState(
            m_playingItem->id, seconds / m_duration);
}

void MainWindow::onDurationChanged(double seconds)
{
    m_duration = seconds;
    m_seekSlider->setRange(0, static_cast<int>(seconds));
    m_timeLabel->setText(formatTime(0) + " / " + formatTime(seconds));
    if (m_playingItem.has_value())
        m_playlistModel->setPlaybackState(m_playingItem->id, 0.0);
}

void MainWindow::onPauseStateChanged(bool paused)
{
    m_playPauseButton->setIcon(
        Icons::icon(paused ? Icons::PlayArrow : Icons::Pause,
                    ThemeManager::onAccent(), 28));
}

void MainWindow::onFileEnded()
{
    cancelAutoThumbnailJob(false);
    m_capturePosition.reset();
    // "이어보기": a fully-watched video should start over next time, not
    // resume at the very end. Reset its saved position to 0 BEFORE any
    // branch below (RepeatMode::One re-loads the same file, and the
    // advance branches go through playItemAtRow which would otherwise read
    // a stale value). Clear the in-memory copies too.
    if (m_playingItem.has_value() && m_db.isInitialized())
    {
        (void)m_db.setResumePos(m_playingItem->id, 0.0);
        m_playingItem->resumePos = 0.0;
        if (m_currentItem.has_value()
            && m_currentItem->id == m_playingItem->id)
            m_currentItem->resumePos = 0.0;
    }
    m_pendingResumePos = 0.0;

    switch (m_repeatMode)
    {
    case RepeatMode::One:
        // 재생 중이던 파일 처음부터 다시 재생 (선택 항목이 아니라)
        if (m_playingItem.has_value())
            requestPlayback(m_playingItem->filePath, m_playingItem);
        break;

    case RepeatMode::All:
        {
            const int row  = currentPlayingRow();
            const int last = m_playlistModel->rowCount() - 1;
            if (last < 0)
                break;
            const int next = (row < last) ? row + 1 : 0;   // 마지막이면 처음으로
            playItemAtRow(next);
        }
        break;

    case RepeatMode::None:
    default:
        {
            const int row = currentPlayingRow();
            const int last = m_playlistModel->rowCount() - 1;
            if (row >= 0 && row < last)
            {
                onPlayNext();
            }
        }
        break;
    }
    // Keep the finished item as navigation anchor only while resolving
    // the next row. This also covers a cancelled or filtered-out advance.
    if (!m_loadingItem && !m_mpvWidget->hasFile())
        clearPlaybackState();
}

// ============================================================
// Slots — seek slider
// ============================================================

void MainWindow::onSeekSliderPressed()
{
    m_userSeeking = true;
}

void MainWindow::onSeekSliderReleased()
{
    m_userSeeking = false;
    m_mpvWidget->seek(static_cast<double>(m_seekSlider->value()));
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
        .arg(m_currentItem->id)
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

    const int mediaId = m_currentItem->id;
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

// ============================================================
// Event filter — double-click on thumbnail label = import image
// ============================================================

bool MainWindow::eventFilter(QObject* obj, QEvent* event)
{
    // Returning from Alt+Tab must restore a neutral focus target. If search
    // had focus, Left/Right would edit its caret instead of firing the
    // window-scoped video navigation shortcuts.
    if (obj == this && event->type() == QEvent::WindowActivate)
    {
        QTimer::singleShot(0, this, [this]() {
            if (isActiveWindow() && m_searchEdit && m_searchEdit->hasFocus())
                setFocus(Qt::ActiveWindowFocusReason);
        });
    }

    // Fullscreen OSD auto-show/hide: any mouse movement reveals BOTH the
    // bottom controls overlay and the top title overlay; the single-shot
    // m_fsHideTimer hides them together after a short idle period.
    if (isFullScreen() && event->type() == QEvent::MouseMove)
    {
        // Show on movement.
        if (!m_controlsBar->isVisible())
        {
            positionFsControlsBar();
            m_controlsBar->show();
            // raise() keeps the overlay painted above the native mpv HWND —
            // same trick the controls bar has always relied on.
            m_controlsBar->raise();
        }
        if (m_fsTitleLabel && !m_fsTitleLabel->isVisible())
        {
            updateFsTitle();        // also re-positions while fullscreen
            m_fsTitleLabel->show();
            m_fsTitleLabel->raise();
        }

        // Restart the idle countdown on every move so the OSD stays up
        // while the mouse is active and hides once it settles.
        m_fsHideTimer->start();
        // Do not consume — let the event reach its target.
    }

    // ── Mouse-wheel routing by cursor position ───────────────────────────
    // Windows delivers WM_MOUSEWHEEL to the focused window, not the one
    // under the cursor; mpv's WS_DISABLED render HWND keeps focus off the
    // playlist, so a wheel spin over the list would otherwise do nothing.
    // Re-dispatch by where the cursor actually is: over the playlist →
    // scroll the list (consume). Anywhere else falls through untouched, so
    // the video area still gets its volume gesture (MpvPlayerWidget) and the
    // rating / filter spin boxes keep their own wheel-to-value behaviour.
    if (event->type() == QEvent::Wheel && m_playlistView)
    {
        QWidget* under = QApplication::widgetAt(QCursor::pos());
        if (under && (under == m_playlistView
                      || m_playlistView->isAncestorOf(under)))
        {
            auto* we = static_cast<QWheelEvent*>(event);
            const int notches = we->angleDelta().y() / 120;   // one notch = 120
            if (notches != 0)
            {
                QScrollBar* sb = m_playlistView->verticalScrollBar();
                // Scrollbar step is items (ScrollPerItem) or pixels
                // (ScrollPerPixel); either way honour the OS wheel speed.
                sb->setValue(sb->value()
                             - notches * QApplication::wheelScrollLines()
                                       * sb->singleStep());
            }
            return true;
        }
    }

    // ── Drag-and-drop onto the playlist view ─────────────────────────────
    if (obj == m_playlistView)
    {
        if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove)
        {
            // QDragEnterEvent and QDragMoveEvent both derive QDropEvent.
            // Casting a DragMove event to its sibling/derived enter type is
            // undefined behaviour even though their APIs happen to overlap.
            auto* de = static_cast<QDropEvent*>(event);
            if (de->mimeData()->hasUrls())
            {
                de->acceptProposedAction();
                return true;
            }
        }
        else if (event->type() == QEvent::Drop)
        {
            auto* de = static_cast<QDropEvent*>(event);
            if (de->mimeData()->hasUrls())
            {
                de->acceptProposedAction();

                int bumped = 0;
                const int added = addVideosToFront(
                    collectDroppedVideos(de->mimeData()), &bumped);

                if (added + bumped > 0)
                {
                    refreshPlaylist();
                    statusBar()->showMessage(dropSummary(added, bumped), 3000);
                }
                return true;
            }
        }
    }

    // ── Drag-and-drop onto the video area ────────────────────────────────
    // Same accept logic as the playlist, but on drop we add the files AND
    // immediately play the first one (openExternalFile bumps it to the front
    // and starts playback). Dropping onto the playlist only adds.
    if (obj == m_mpvWidget)
    {
        if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove)
        {
            auto* de = static_cast<QDropEvent*>(event);
            if (de->mimeData()->hasUrls())
            {
                de->acceptProposedAction();
                return true;
            }
        }
        else if (event->type() == QEvent::Drop)
        {
            auto* de = static_cast<QDropEvent*>(event);
            if (de->mimeData()->hasUrls())
            {
                de->acceptProposedAction();

                const QStringList videos = collectDroppedVideos(de->mimeData());
                int bumped = 0;
                const int added = addVideosToFront(videos, &bumped);

                if (!videos.isEmpty())
                {
                    // Bumps the first file once more (now topmost), plays
                    // it and refreshes the playlist.
                    openExternalFile(videos.first());
                    if (added + bumped > 0)
                        statusBar()->showMessage(
                            dropSummary(added, bumped) + " · 재생 시작", 3000);
                }
                return true;
            }
        }
    }

    if (obj == m_thumbnailLabel && event->type() == QEvent::MouseButtonDblClick)
    {
        // Preview popup — only if there's actually an image attached.
        // "이미지 가져오기" lives on its dedicated button now.
        if (m_currentItem.has_value()
            && !m_currentItem->thumbnailPath.isEmpty())
        {
            const QPixmap px(m_currentItem->thumbnailPath);
            if (!px.isNull())
            {
                ImageViewerDialog dlg(px,
                                      m_currentItem->title,
                                      this);
                dlg.exec();
            }
        }
        return true;
    }

    // ── Seek-bar hover thumbnail preview ─────────────────────────────────
    // Observe-only: we never consume MouseMove so QSlider keeps handling
    // its own click/drag seek. Leave hides the popup.
    if (obj == m_seekSlider)
    {
        if (event->type() == QEvent::MouseMove)
        {
            auto* me = static_cast<QMouseEvent*>(event);
            showSeekPreviewAt(me->pos().x());
            return false;   // do NOT interfere with seek handling
        }
        if (event->type() == QEvent::Leave)
        {
            if (m_seekPreview)
                m_seekPreview->hide();
            return false;
        }
    }

    return QMainWindow::eventFilter(obj, event);
}

// ============================================================
// Seek-bar hover thumbnail preview
// ============================================================

// Lazily create the frameless top-level popup. Qt::ToolTip keeps it above
// other windows and out of the taskbar; WA_TransparentForMouseEvents stops
// it ever stealing hover/clicks from the slider beneath the cursor.
void MainWindow::ensureSeekPreview()
{
    if (m_seekPreview)
        return;

    m_seekPreview = new QLabel(nullptr,
                               Qt::ToolTip
                                 | Qt::FramelessWindowHint
                                 | Qt::WindowStaysOnTopHint);
    m_seekPreview->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_seekPreview->setAttribute(Qt::WA_ShowWithoutActivating);
    m_seekPreview->setAlignment(Qt::AlignCenter);
}

// (Re)load the index-sheet pixmap for the currently-playing item, but only
// when the source path actually changed — so repeated mouse-moves are cheap.
// Clears the cache when there's no playing item or no index sheet.
void MainWindow::refreshSeekPreviewSheet()
{
    const QString path = m_playingItem && m_playingItem->isIndexSheet
                             ? m_playingItem->thumbnailPath
                             : QString();

    if (path == m_seekPreviewSheetPath)
        return;   // already cached (or already-empty)

    m_seekPreviewSheetPath = path;
    if (path.isEmpty())
        m_seekPreviewSheet = QPixmap();
    else
        m_seekPreviewSheet = QPixmap(path);   // null if the file is missing
}

// Compose + position the popup for a hover at sliderX (local x within the
// slider). Shows the time caption always; adds a cropped index-sheet cell
// when a sheet exists.
//
// Index-sheet grid geometry — from reference/index_sheet.py:
//   COLS = 4, ROWS = 3, FRAME_COUNT = 12 (cells time-ordered L→R, T→B).
//   A header strip of HEADER_H = 96 px (at TARGET_WIDTH = 1920) sits above
//   the grid; there are NO side or bottom margins and no inter-cell padding.
//   cell_w = sheetW / COLS;  cell_h = (sheetH - header) / ROWS.
// The sheet is saved at 1920px wide but may be displayed/stored scaled, so
// we derive the header proportionally (96/1080-ish would be wrong) — the
// script reserves a FIXED 96px header at 1920 width, i.e. header scales with
// the sheet's actual width: header = sheetW * (96 / 1920).
void MainWindow::showSeekPreviewAt(int sliderX)
{
    // Only when a file is actually loaded.
    const double dur = m_mpvWidget ? m_mpvWidget->duration() : m_duration;
    if (dur <= 0.0 || m_seekSlider->width() <= 0)
    {
        if (m_seekPreview)
            m_seekPreview->hide();
        return;
    }

    ensureSeekPreview();
    refreshSeekPreviewSheet();

    // fraction of the timeline under the cursor (clamped to the bar).
    double frac = static_cast<double>(sliderX)
                  / static_cast<double>(m_seekSlider->width());
    frac = std::clamp(frac, 0.0, 1.0);

    const double tSec = frac * dur;
    const QString caption = formatTime(tSec);

    // ── grid constants (reference/index_sheet.py) ──
    constexpr int kCols       = 4;     // COLS
    constexpr int kRows       = 3;     // ROWS
    constexpr int kSheetRefW  = 1920;  // TARGET_WIDTH
    constexpr int kHeaderRefH = 96;    // HEADER_H at TARGET_WIDTH

    constexpr int kPreviewW = 160;     // popup image width (px)

    // Build the image part (a cropped cell) when we have a usable sheet.
    QPixmap cropped;
    if (!m_seekPreviewSheet.isNull())
    {
        const int sheetW = m_seekPreviewSheet.width();
        const int sheetH = m_seekPreviewSheet.height();

        // Header scales with the sheet's actual width (the script reserves a
        // fixed 96px header at a 1920px-wide canvas, so 96/1920 of the width).
        const int header =
            static_cast<int>(std::lround(
                static_cast<double>(sheetH > 0 ? sheetW : 0)
                * kHeaderRefH / kSheetRefW));

        const int gridH = sheetH - header;
        if (gridH > 0 && sheetW > 0)
        {
            const int cellCount = kCols * kRows;
            int idx = static_cast<int>(std::floor(frac * cellCount));
            idx = std::clamp(idx, 0, cellCount - 1);

            const int col = idx % kCols;
            const int row = idx / kCols;

            const int cellW = sheetW / kCols;
            const int cellH = gridH / kRows;

            const QRect cell(col * cellW,
                             header + row * cellH,
                             cellW,
                             cellH);
            cropped = m_seekPreviewSheet.copy(cell)
                          .scaledToWidth(kPreviewW,
                                         Qt::SmoothTransformation);
        }
    }

    // ── compose: optional frame on top, caption bar underneath ──
    const QFont capFont = m_seekPreview->font();
    const QFontMetrics fm(capFont);
    const int capH = fm.height() + 8;          // caption bar height
    const int imgH = cropped.isNull() ? 0 : cropped.height();
    const int imgW = cropped.isNull() ? 0 : cropped.width();

    const int compW = std::max(kPreviewW, imgW);
    const int compH = imgH + capH;

    QPixmap composed(compW, compH);
    composed.fill(QColor(20, 20, 20));

    QPainter p(&composed);
    if (!cropped.isNull())
        p.drawPixmap((compW - imgW) / 2, 0, cropped);

    // caption bar background + centred MM:SS text
    p.fillRect(QRect(0, imgH, compW, capH), QColor(0, 0, 0, 200));
    p.setPen(QColor(240, 240, 240));
    p.setFont(capFont);
    p.drawText(QRect(0, imgH, compW, capH),
               Qt::AlignCenter, caption);
    p.end();

    m_seekPreview->setFixedSize(compW, compH);
    m_seekPreview->setPixmap(composed);

    // ── position in GLOBAL coords: centred on the cursor x, just above the
    // slider, clamped to the screen the slider sits on. ──
    const QPoint globalSliderTopLeft =
        m_seekSlider->mapToGlobal(QPoint(0, 0));
    int gx = globalSliderTopLeft.x() + sliderX - compW / 2;
    int gy = globalSliderTopLeft.y() - compH - 8;   // 8px gap above the bar

    if (QScreen* scr = m_seekSlider->screen())
    {
        const QRect avail = scr->availableGeometry();
        gx = std::clamp(gx, avail.left(), avail.right() - compW + 1);
        if (gy < avail.top())
            gy = avail.top();
    }

    m_seekPreview->move(gx, gy);
    m_seekPreview->show();
    m_seekPreview->raise();
}

// ============================================================
// Private helpers
// ============================================================

void MainWindow::loadCurrentItem(const MediaItem& item)
{
    // Populate rating / memo fields. m_suppressMetaDirty stops the
    // valueChanged / textChanged signals these setters fire from marking
    // the freshly-loaded entry dirty — dirty should mean "the human typed
    // something", not "we refreshed the widgets from disk".
    m_suppressMetaDirty = true;
    m_ratingSpinBox->setValue(item.rating);
    m_memoEdit->setPlainText(item.memo);
    m_suppressMetaDirty = false;

    m_metaDirty      = false;
    m_metaDirtyForId = item.id;

    // Show the index-sheet thumbnail
    updateThumbnailDisplay(item.thumbnailPath);
}

bool MainWindow::flushPendingMetaEdits()
{
    // A modal save prompt can dispatch playback/IPC events recursively.
    if (m_savingMeta)
        return false;
    if (!m_metaDirty || m_metaDirtyForId == 0)
        return true;
    const QScopedValueRollback<bool> saving(m_savingMeta, true);

    // Persist against the id the edits were made FOR, not whatever
    // m_currentItem happens to be now (flush usually runs mid-selection-
    // change).
    const int     rating = m_ratingSpinBox->value();
    const QString memo   = m_memoEdit->toPlainText();
    const int     id     = m_metaDirtyForId;

    while (!m_db.updateMetadata(id, rating, memo))
    {
        const auto answer = QMessageBox::warning(
            this, "자동 저장 실패",
            "평점과 메모를 저장하지 못했습니다.\n"
            "다시 시도하거나 변경 사항을 버릴 수 있습니다. 취소하면 편집을 계속합니다.",
            QMessageBox::Retry | QMessageBox::Discard | QMessageBox::Cancel,
            QMessageBox::Retry);
        if (answer == QMessageBox::Discard)
        {
            if (m_currentItem)
                loadCurrentItem(*m_currentItem);
            m_metaDirty = false;
            return true;
        }
        if (answer != QMessageBox::Retry)
            return false;
    }

    if (m_currentItem.has_value() && m_currentItem->id == id)
    {
        m_currentItem->rating = rating;
        m_currentItem->memo   = memo;
        m_playlistModel->updateItem(*m_currentItem, /*thumbnailChanged=*/false);
    }
    else if (auto opt = m_db.getMediaById(id); opt.has_value())
    {
        m_playlistModel->updateItem(*opt, /*thumbnailChanged=*/false);
    }

    m_metaDirty = false;
    statusBar()->showMessage("평점 / 메모가 자동 저장되었습니다", 2500);
    return true;
}

void MainWindow::updateThumbnailDisplay(const QString& path)
{
    if (!path.isEmpty())
    {
        const QPixmap px(path);
        if (!px.isNull())
        {
            // Hand the native-resolution pixmap to ThumbnailLabel —
            // it will rescale automatically on every resizeEvent.
            m_thumbnailLabel->setSourcePixmap(px);
            return;
        }
    }

    m_thumbnailLabel->clearSource();
    m_thumbnailLabel->setText("미리보기 없음");
}

void MainWindow::refreshPlaylist()
{
    m_playlistModel->loadFromDatabase(m_db);
}

// Register dropped videos and surface them at the top of the playlist.
// Files already in the library are not duplicated, just bumped to the
// front — otherwise dropping a folder whose videos were scanned earlier
// appears to add "only one" (the one that gets played), with the rest
// stranded deep in the list at their old date_added.
//
// Iterated in REVERSE so the last bump (highest date_added) is the first
// dropped file: the group ends up on top in its natural order.
int MainWindow::addVideosToFront(const QStringList& paths, int* bumpedOut)
{
    int added  = 0;
    int bumped = 0;
    for (auto it = paths.crbegin(); it != paths.crend(); ++it)
    {
        bool inserted = false;
        if (!m_db.addMediaFileToFront(*it, findIndexSheetFor(*it), &inserted))
            continue;
        if (inserted) ++added;
        else          ++bumped;
    }
    if (bumpedOut)
        *bumpedOut = bumped;
    return added;
}

// "이어보기": persist the position of whatever is currently playing.
// Called just before we switch away (playItemAtRow / openExternalFile) and
// on shutdown. Guarded so we never overwrite a good saved point with 0 or
// an at-the-very-end value.
void MainWindow::saveCurrentResumePos()
{
    if (!m_playingItem.has_value() || !m_db.isInitialized())
        return;

    const double pos = viewingPosition();
    const double dur = m_mpvWidget->duration();

    // Sane = past the start and not within the last few seconds of the
    // file (mirrors the "meaningful" restore test, so anything we store is
    // worth resuming to). When duration is unknown (0) accept any positive
    // position.
    const bool sane = pos > 0.0 && (dur <= 0.0 || pos <= dur - 5.0);
    if (!sane)
        return;

    (void)m_db.setResumePos(m_playingItem->id, pos);

    // Keep the in-memory optionals in sync so a re-play of the same entry
    // (e.g. double-clicking the row again) resumes immediately. We do NOT
    // touch the model here: resume_pos isn't displayed, and updateItem
    // resets the model — which would clobber the current index right when
    // callers like onFileEnded's "전체 반복" branch depend on it. The DB is
    // the source of truth and re-loads on the next refresh.
    m_playingItem->resumePos = pos;
    if (m_currentItem.has_value() && m_currentItem->id == m_playingItem->id)
        m_currentItem->resumePos = pos;
}

void MainWindow::playItemAtRow(int row)
{
    auto optItem = m_playlistModel->itemAt(row);
    if (!optItem || !selectPlaylistItem(optItem->id))
        return;

    // Was this same entry the one just playing? (Re-watch of the current
    // row — e.g. a double-click — where the model's resume_pos is stale.)
    const bool replayingSame =
        m_playingItem.has_value() && m_playingItem->id == optItem->id;

    // Save the original viewing position before requestPlayback cancels
    // any outstanding capture. No need to seek the outgoing file back.
    saveCurrentResumePos();

    // The model's cached resume_pos can be stale (it isn't refreshed on
    // every save). Pull the authoritative value straight from the DB so a
    // resume works even without an intervening playlist reload.
    if (m_db.isInitialized())
        if (auto fresh = m_db.getMediaById(optItem->id); fresh.has_value())
            optItem->resumePos = fresh->resumePos;

    // If we just saved the outgoing position for this very entry, that
    // freshly-saved value is the one to resume from.
    if (replayingSame && m_playingItem.has_value())
        optItem->resumePos = m_playingItem->resumePos;

    m_currentItem->resumePos = optItem->resumePos;

    // Arm a resume seek (applied once fileLoaded fires) when the option is
    // on and the saved position is "meaningful": at least a few seconds in
    // and not basically-finished. Otherwise start from the beginning.
    double resumeAt = 0.0;
    if (m_resumeEnabled)
    {
        // Duration is unknown until the file loads, so "meaningful" here
        // collapses to "at least a few seconds in" (the not-near-the-end
        // check already happened when we SAVED — we never store a position
        // within 5s of the end). We never store an at-the-end position
        // (onFileEnded resets to 0), so this is sufficient.
        const double rp = m_currentItem->resumePos;
        if (rp >= 5.0)
            resumeAt = rp;
    }

    requestPlayback(m_currentItem->filePath, optItem, resumeAt);
}

// ------------------------------------------------------------
// Play a file handed to us from the outside world (command line).
//
// Windows passes the media path as argv[1] when the user double-clicks an
// associated file or picks us from "Open with". We register the file in
// the DB (idempotent — duplicate paths are rejected by the UNIQUE
// constraint) so it joins the playlist and gets next/prev navigation plus
// its "<basename>_index.*" thumbnail, then play it through the normal
// playlist path.
// ------------------------------------------------------------
void MainWindow::openExternalFile(const QString& path)
{
    const QString abs = QFileInfo(path).absoluteFilePath();
    const QFileInfo fileInfo(abs);
    if (abs.isEmpty() || !fileInfo.exists() || !fileInfo.isFile())
    {
        qWarning() << "[OpenFile] file not found:" << path;
        return;
    }

    qDebug() << "[OpenFile] external open request:" << abs;

    cancelAutoThumbnailJob(true);

    // "이어보기": persist the position of whatever is currently playing
    // before we switch to the externally-opened file. The DB path below
    // ends in playItemAtRow (which also saves), but doing it here too
    // covers the direct-loadFile fallback at the end.
    saveCurrentResumePos();

    if (m_db.isInitialized())
    {
        // Clear any persisted search / min-rating filter, otherwise the
        // freshly-added entry could be hidden and we'd never be able to
        // select it in the playlist. Setting the widgets drives the model
        // (and persistence) through the normal signal path.
        if (m_searchEdit && !m_searchEdit->text().isEmpty())
            m_searchEdit->clear();
        if (m_minRatingSpinBox && m_minRatingSpinBox->value() != 0)
            m_minRatingSpinBox->setValue(0);

        const QString indexSheet = findIndexSheetFor(abs);
        (void)m_db.addMediaFile(abs, indexSheet);   // INSERT OR IGNORE

        // Move the entry to the top of the list — for both a brand-new
        // insert (already "now") and a re-watch of an existing file.
        if (const auto item = m_db.getMediaByPath(abs))
        {
            (void)m_db.bumpToFront(item->id);
            refreshPlaylist();

            const int row = m_playlistModel->rowForId(item->id);
            if (row >= 0)
            {
                playItemAtRow(row);
                if (m_currentItem && m_currentItem->id == item->id)
                    m_playlistView->scrollTo(m_playlistView->currentIndex(),
                                             QAbstractItemView::PositionAtTop);
                return;
            }
        }
    }

    // Fallback: DB unavailable, or the entry somehow couldn't be located.
    // Play the file directly so the user still sees their video.
    if (!flushPendingMetaEdits())
        return;
    m_currentItem.reset();
    requestPlayback(abs, std::nullopt);
}

int MainWindow::currentPlaylistRow() const
{
    const QModelIndex idx = m_playlistView->currentIndex();
    return idx.isValid() ? idx.row() : -1;
}

int MainWindow::currentPlayingRow() const
{
    // Key off the item actually PLAYING (not the selection) so that
    // highlighting another row mid-playback doesn't redirect the queue.
    const auto& anchor = m_loadingItem ? m_loadingItem : m_playingItem;
    if (anchor)
    {
        const int row = m_playlistModel->rowForId(anchor->id);
        if (row >= 0)
            return row;
    }
    return currentPlaylistRow();
}

QString MainWindow::formatTime(double seconds) const
{
    const int total = static_cast<int>(seconds);
    const int h     = total / 3600;
    const int m     = (total % 3600) / 60;
    const int s     = total % 60;

    if (h > 0)
    {
        return QString("%1:%2:%3")
            .arg(h)
            .arg(m, 2, 10, QChar('0'))
            .arg(s, 2, 10, QChar('0'));
    }

    return QString("%1:%2")
        .arg(m, 2, 10, QChar('0'))
        .arg(s, 2, 10, QChar('0'));
}

// ============================================================
// Fullscreen controls-bar overlay helpers
// ============================================================

void MainWindow::positionFsControlsBar()
{
    if (!m_controlsBar) return;
    int h = m_controlsBar->sizeHint().height();
    m_controlsBar->setGeometry(0, height() - h - 20, width(), h);
}

// Top-center OSD title, mirroring positionFsControlsBar(). The label sizes to
// its text (sizeHint) and is clamped so a very long title can't overflow the
// window width.
void MainWindow::positionFsTitle()
{
    if (!m_fsTitleLabel) return;
    QSize sh = m_fsTitleLabel->sizeHint();
    int w = qMin(sh.width(), width() - 40);
    int x = (width() - w) / 2;
    m_fsTitleLabel->setGeometry(x, 20, w, sh.height());
}

// Pick the best available title for the OSD: the playing item, else the
// selected item, else the bare file name of whatever is playing.
void MainWindow::updateFsTitle()
{
    if (!m_fsTitleLabel) return;

    QString text;
    if (m_playingItem.has_value() && !m_playingItem->title.isEmpty())
        text = m_playingItem->title;
    else if (m_currentItem.has_value() && !m_currentItem->title.isEmpty())
        text = m_currentItem->title;
    else if (m_playingItem.has_value())
        text = QFileInfo(m_playingItem->filePath).fileName();
    else if (m_currentItem.has_value())
        text = QFileInfo(m_currentItem->filePath).fileName();

    m_fsTitleLabel->setText(text);
    if (isFullScreen())
        positionFsTitle();
}

void MainWindow::resizeEvent(QResizeEvent* e)
{
    QMainWindow::resizeEvent(e);
    if (isFullScreen())
    {
        positionFsControlsBar();
        positionFsTitle();
    }
}

void MainWindow::closeEvent(QCloseEvent* e)
{
    // Last-chance metadata flush — covers "typed a memo, hit X without
    // saving or switching rows". The auto-flush in onPlaylistItemSelected
    // only fires on selection changes.
    if (!flushPendingMetaEdits())
    {
        e->ignore();
        return;
    }

    // "이어보기": persist the currently-playing item's position so the next
    // launch can resume it. Done here (rather than only on track switches)
    // because quitting mid-playback is the common case.
    saveCurrentResumePos();
    QMainWindow::closeEvent(e);
}
