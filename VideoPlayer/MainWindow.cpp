#include "MainWindow.h"

#include "MpvPlayerWidget.h"
#include "IndexSheetGenerator.h"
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
#include <QFileInfo>
#include <QStandardPaths>
#include <QDir>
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
#include <QDebug>
#include <QPainter>
#include <QFont>
#include <QFontMetrics>
#include <QPointF>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <utility>

// ============================================================
// File-scope helpers
// ============================================================

bool MainWindow::sameLocalPath(const QString& lhs, const QString& rhs)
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
// The delegate requests thumbnails only for painted rows. Size hints never
// fetch model data, even on the first layout of a large playlist.
class PlaylistItemDelegate final : public QStyledItemDelegate
{
public:
    explicit PlaylistItemDelegate(QListView* view)
        : QStyledItemDelegate(view), m_view(view) {}

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
    {
        if (m_view->viewMode() == QListView::IconMode)
            return m_view->gridSize();
        return QSize(m_view->viewport()->width(), qMax(57, option.fontMetrics.height() * 2 + 12));
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override
    {
        using Role = PlaylistModel::MediaRole;
        const auto data = [&index](Role role) { return index.data(static_cast<int>(role)); };
        const bool grid = m_view->viewMode() == QListView::IconMode;
        const bool playing = data(Role::IsPlaying).toBool();
        const bool selected = option.state.testFlag(QStyle::State_Selected);
        const int progress = data(Role::PlaybackProgress).toInt();
        const QColor text = selected ? option.palette.highlightedText().color()
                                     : option.palette.text().color();
        const QColor accent = option.palette.highlight().color();
        const QColor marker = selected ? text : accent;
        const QRect card = option.rect.adjusted(1, 1, -1, -1);

        painter->save();
        painter->setClipRect(option.rect);
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setPen(Qt::NoPen);
        QColor background = accent;
        if (!selected)
            background.setAlpha(option.state.testFlag(QStyle::State_MouseOver) ? 38
                                : playing ? 24 : 0);
        painter->setBrush(background);
        painter->drawRoundedRect(card, 6, 6);
        if (playing)
            painter->fillRect(QRect(card.left(), card.top() + 6, 3, card.height() - 12), marker);

        const QSize thumbSize = m_view->iconSize();
        QRect thumb(QPoint(card.left() + 7, card.top() + 5), thumbSize);
        if (grid)
            thumb.moveCenter(QPoint(card.center().x(), thumb.center().y()));
        else
            thumb.moveCenter(QPoint(thumb.center().x(), card.center().y()));
        const auto pixmap = index.data(Qt::DecorationRole).value<QPixmap>();
        if (!pixmap.isNull())
        {
            QRect image(QPoint(), pixmap.size().scaled(thumb.size(), Qt::KeepAspectRatio));
            image.moveCenter(thumb.center());
            painter->setRenderHint(QPainter::SmoothPixmapTransform);
            painter->drawPixmap(image, pixmap);
        }

        QRect caption = card.adjusted(7, 3, -7, -5);
        if (grid)
            caption.setTop(thumb.bottom() + 4);
        else
            caption.setLeft(thumb.right() + 10);
        const QRect titleRect(caption.left(), caption.top(), caption.width(), caption.height() / 2);
        const QRect infoRect = titleRect.translated(0, titleRect.height());
        QFont titleFont = option.font;
        if (playing)
            titleFont.setBold(true);
        painter->setFont(titleFont);
        painter->setPen(text);
        painter->drawText(titleRect, Qt::AlignVCenter | Qt::AlignLeft,
                          painter->fontMetrics().elidedText(data(Role::Title).toString(),
                                                            Qt::ElideMiddle, titleRect.width()));

        const int rating = data(Role::Rating).toInt();
        QStringList details;
        if (playing)
            details << (progress >= 0 ? QStringLiteral("▶ %1%").arg(progress)
                                     : QStringLiteral("▶ 재생 중"));
        details << (rating > 0 ? QStringLiteral("★ %1").arg(rating) : QStringLiteral("미평가"));
        if (!playing)
            details << QFileInfo(data(Role::FilePath).toString()).suffix().toUpper();
        QFont infoFont = option.font;
        infoFont.setPixelSize(12);
        painter->setFont(infoFont);
        painter->setPen(selected || playing ? text : ThemeManager::iconMuted());
        painter->drawText(infoRect, Qt::AlignVCenter | Qt::AlignLeft,
                          painter->fontMetrics().elidedText(details.join(QStringLiteral("  ·  ")),
                                                            Qt::ElideRight, infoRect.width()));

        if (playing && progress >= 0)
        {
            const QRect rail(caption.left(), card.bottom() - 4, caption.width(), 3);
            QColor muted = marker;
            muted.setAlpha(55);
            painter->fillRect(rail, muted);
            painter->fillRect(QRect(rail.topLeft(), QSize(qRound(rail.width() * progress / 100.0), 3)),
                              marker);
        }
        if (option.state.testFlag(QStyle::State_HasFocus))
        {
            painter->setBrush(Qt::NoBrush);
            painter->setPen(QPen(text, 1, Qt::DashLine));
            painter->drawRoundedRect(card.adjusted(1, 1, -1, -1), 5, 5);
        }
        painter->restore();
    }

private:
    QListView* m_view;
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
    setupPlaybackLinks();
    refreshShortcutHints();
    updateSidePanelButton();   // tooltip needs the (possibly customised) shortcut
    updateModeButtons();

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
        m_playlistModel->setPeopleFilter(s.value("filter/people").toStringList(),
                                         s.value("filter/unclassified", false).toBool());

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
            // Reading a tooltip, choosing a tool or dragging the playhead
            // should not make the bar disappear under the pointer.
            if (m_controlsBar->underMouse() || m_userSeeking
                || m_volumeSlider->isSliderDown() || QApplication::activePopupWidget()
                || m_controlsBar->isAncestorOf(QApplication::focusWidget()))
            {
                m_fsHideTimer->start();
                return;
            }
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
            "재생목록 저장 모듈을 찾을 수 없습니다.\n"
            "설치 폴더의 sqldrivers\\qsqlite.dll 파일을 확인하거나 다시 설치하세요.";

        qWarning() << "[DB] QSQLITE driver unavailable";
        QTimer::singleShot(0, this, [this, msg]()
        {
            QMessageBox::critical(this, "재생목록 오류", msg);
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
            QMessageBox::critical(this, "재생목록 오류",
                "SQLite 데이터베이스를 열지 못했습니다.\n\n"
                "경로: " + dbPath + "\n\n"
                "로그 파일을 확인하세요:\n" + logPath);
        });

        statusBar()->showMessage("DB 초기화 실패 — 로그 파일 확인 필요", 0);
        return;
    }

    qDebug() << "[DB] initialised OK:" << dbPath;
    statusBar()->showMessage("영상을 열거나 재생목록에 추가하세요.", 3500);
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
    m_fsTitleLabel->setTextFormat(Qt::PlainText);
    m_fsTitleLabel->setStyleSheet(
        "background: rgba(0,0,0,160); color: #fff; font-size: 18px;"
        " padding: 8px 14px; border-radius: 8px;");
    m_fsTitleLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_fsTitleLabel->setFocusPolicy(Qt::NoFocus);
    m_fsTitleLabel->hide();
    setupPlaybackOverlays();
}

void MainWindow::setupPlaybackOverlays()
{
    // Like the fullscreen controls, these are siblings of the video container.
    // Native children can stack above the embedded libmpv HWND on Windows.
    m_playbackNotice = new QLabel(this);
    m_playbackNotice->setObjectName("PlaybackNotice");
    m_playbackNotice->setAttribute(Qt::WA_NativeWindow);
    m_playbackNotice->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_playbackNotice->setTextFormat(Qt::PlainText);
    m_playbackNotice->setAlignment(Qt::AlignCenter);
    m_playbackNotice->hide();
    m_noticeTimer = new QTimer(this);
    m_noticeTimer->setSingleShot(true);
    connect(m_noticeTimer, &QTimer::timeout, m_playbackNotice, &QWidget::hide);

    auto* panel = new QFrame(this);
    m_playbackErrorPanel = panel;
    panel->setObjectName("PlaybackErrorPanel");
    panel->setAttribute(Qt::WA_NativeWindow);
    panel->hide();
    auto* layout = new QVBoxLayout(panel);
    layout->setContentsMargins(14, 10, 14, 10);
    layout->setSpacing(6);
    auto* heading = new QLabel(tr("영상을 재생할 수 없습니다"), panel);
    heading->setProperty("sectionTitle", true);
    heading->setAlignment(Qt::AlignCenter);
    layout->addWidget(heading);
    m_playbackErrorMessage = new QLabel(panel);
    m_playbackErrorMessage->setTextFormat(Qt::PlainText);
    m_playbackErrorMessage->setAlignment(Qt::AlignCenter);
    m_playbackErrorMessage->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    layout->addWidget(m_playbackErrorMessage);
    auto* actions = new QHBoxLayout;
    auto* retry = new QPushButton(tr("다시 시도"), panel);
    retry->setObjectName("AccentButton");
    auto* locate = new QPushButton(tr("폴더에서 누락 영상 찾기…"), panel);
    locate->setObjectName("LocateMissingFiles");
    locate->setVisible(m_db.isInitialized());
    layout->addWidget(locate);
    connect(locate, &QPushButton::clicked, this, [this] {
        manageFileLinks(LibraryLinks::Mode::Folder);
    });
    auto* dismiss = new QPushButton(tr("닫기"), panel);
    actions->addStretch();
    actions->addWidget(retry);
    actions->addWidget(dismiss);
    actions->addStretch();
    layout->addLayout(actions);
    connect(retry, &QPushButton::clicked, this, [this] {
        // The playlist selection may have changed since this request failed.
        auto item = m_db.isInitialized() ? m_db.getMediaByPath(m_retryPath) : std::nullopt;
        requestPlayback(m_retryPath, std::move(item), m_retryPosition);
    });
    connect(dismiss, &QPushButton::clicked, this, [this] {
        m_playbackErrorPanel->hide();
        m_retryPath.clear();
        if (m_welcomePanel)
            m_welcomePanel->show();
        setFocus();
    });
}

void MainWindow::positionPlaybackOverlays()
{
    if (!m_mpvWidget || !m_playbackErrorPanel)
        return;
    const QRect video(m_mpvWidget->mapTo(this, QPoint()), m_mpvWidget->size());
    if (!m_playbackErrorPanel->isHidden())
    {
        const int width = qBound(200, video.width() - 24, 500);
        const auto fm = m_playbackErrorMessage->fontMetrics();
        m_playbackErrorMessage->setText(fm.elidedText(
            m_playbackErrorMessage->toolTip(), Qt::ElideMiddle, width - 32));
        QRect box(0, 0, width, m_playbackErrorPanel->sizeHint().height());
        box.moveCenter(video.center());
        m_playbackErrorPanel->setGeometry(box);
        m_playbackErrorPanel->raise();
    }
    if (!m_playbackNotice->isHidden())
    {
        QRect box(QPoint(), m_playbackNotice->sizeHint());
        box.setWidth(qMin(box.width(), video.width() - 16));
        box.moveCenter(video.center());
        box.moveTop(video.top() + qBound(8, video.height() / 6, 80));
        m_playbackNotice->setGeometry(box);
        m_playbackNotice->raise();
    }
}

void MainWindow::showPlaybackNotice(const QString& text)
{
    if (!isVisible() || !m_playbackErrorPanel->isHidden())
        return;
    m_playbackNotice->setText(text);
    m_playbackNotice->show();
    positionPlaybackOverlays();
    m_noticeTimer->start(1500);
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
    layout->setSpacing(6);

    // ---- Search + Add / Remove ----
    auto* searchRow = new QHBoxLayout;
    searchRow->setSpacing(6);

    m_searchEdit = new QLineEdit;
    m_searchEdit->setPlaceholderText("제목 검색…");
    m_searchEdit->setAccessibleName("재생목록 제목 검색");
    m_searchEdit->setFocusPolicy(Qt::StrongFocus);
    m_searchEdit->setClearButtonEnabled(true);
    m_searchEdit->addAction(Icons::icon(Icons::Search, ThemeManager::iconMuted(), 18),
                            QLineEdit::LeadingPosition);
    searchRow->addWidget(m_searchEdit);

    m_addButton = makeIconButton(Icons::Add, "영상 파일 추가");
    connect(m_addButton, &QPushButton::clicked, this, &MainWindow::onAddFiles);
    searchRow->addWidget(m_addButton);

    m_addFolderButton = makeIconButton(Icons::FolderOpen, "폴더 추가 (하위 폴더 포함)");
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
        starLabel->setBuddy(m_minRatingSpinBox);
        m_minRatingSpinBox->setAccessibleName("최소 평점");
        m_minRatingSpinBox->setRange(0, 100);
        m_minRatingSpinBox->setSingleStep(5);
        m_minRatingSpinBox->setValue(0);
        m_minRatingSpinBox->setSpecialValueText("전체");   // 0 → "전체" 표시
        m_minRatingSpinBox->setButtonSymbols(QAbstractSpinBox::NoButtons);
        m_minRatingSpinBox->setAlignment(Qt::AlignCenter);
        m_minRatingSpinBox->setFixedWidth(70);
        m_minRatingSpinBox->setToolTip("스크롤 또는 입력 · 0 = 전체 표시");
        filterRow->addWidget(m_minRatingSpinBox);

        filterRow->addStretch();
        m_filterResetButton = new QPushButton("필터 모두 해제");
        m_filterResetButton->setToolTip("검색어와 최소 평점, 인물 조건을 모두 지웁니다");
        connect(m_filterResetButton, &QPushButton::clicked, this, &MainWindow::resetLibraryFilters);
        filterRow->addWidget(m_filterResetButton);

        layout->addLayout(filterRow);
        m_peopleFilterButton = new QPushButton(panel);
        m_peopleFilterButton->setVisible(false);
        m_peopleFilterButton->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        connect(m_peopleFilterButton, &QPushButton::clicked, this, &MainWindow::showPeopleFilter);
        layout->addWidget(m_peopleFilterButton);
    }

    // ---- Playlist ----
    m_playlistModel = new PlaylistModel(this);

    auto* playlistHeader = new QHBoxLayout;
    auto* playlistTitle = new QLabel("재생목록", panel);
    playlistTitle->setProperty("sectionTitle", true);
    playlistHeader->addWidget(playlistTitle);
    playlistHeader->setSpacing(3);
    m_playlistCountLabel = new QLabel(panel);
    m_playlistCountLabel->setProperty("secondaryText", true);
    m_playlistCountLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_playlistCountLabel->setContentsMargins(4, 0, 0, 0);
    playlistHeader->addWidget(m_playlistCountLabel, 1);

    m_jumpToPlayingButton = makeIconButton(Icons::MyLocation, "재생 중인 영상으로 이동", 32);
    connect(m_jumpToPlayingButton, &QPushButton::clicked, this, &MainWindow::jumpToPlayingItem);
    playlistHeader->addWidget(m_jumpToPlayingButton);
    m_playlistViewButton = makeIconButton(Icons::ViewModule, "그리드 보기", 32);
    connect(m_playlistViewButton, &QPushButton::clicked, this, [this] {
        applyPlaylistViewMode(!m_playlistGridMode);
        QSettings().setValue("ui/playlistView", m_playlistGridMode ? "grid" : "list");
    });
    playlistHeader->addWidget(m_playlistViewButton);
    m_playlistMoreButton = makeIconButton(Icons::MoreHoriz, "재생목록 더보기", 32);
    m_playlistMoreButton->setObjectName("PlaylistMoreButton");
    auto* moreMenu = new QMenu(m_playlistMoreButton);
    m_playlistMoreButton->setMenu(moreMenu);
    setupPeopleMenu(moreMenu);
    addFileLinkMenu(moreMenu);
    moreMenu->addSeparator();
    m_clearPlaylistButton = moreMenu->addAction("재생목록 전체 삭제…");
    m_clearPlaylistButton->setObjectName("ClearPlaylistButton");
    m_clearPlaylistButton->setIcon(Icons::icon(Icons::Delete, ThemeManager::danger(), 18));
    m_clearPlaylistButton->setEnabled(false);
    connect(m_clearPlaylistButton, &QAction::triggered, this, &MainWindow::onClearPlaylist);
    playlistHeader->addWidget(m_playlistMoreButton);
    layout->addLayout(playlistHeader);

    auto* librarySplitter = new QSplitter(Qt::Vertical, panel);
    librarySplitter->setObjectName("LibrarySplitter");
    librarySplitter->setHandleWidth(6);
    librarySplitter->setChildrenCollapsible(false);
    layout->addWidget(librarySplitter, 1);
    auto* library = new QWidget;
    auto* libraryLayout = new QVBoxLayout(library);
    libraryLayout->setContentsMargins(0, 0, 0, 0);
    libraryLayout->setSpacing(4);
    librarySplitter->addWidget(library);

    m_playlistView = new QListView;
    m_playlistView->setAccessibleName("재생목록");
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
    m_playlistView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_playlistEmptyHint = new QLabel(m_playlistView->viewport());
    m_playlistEmptyHint->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_playlistEmptyHint->setProperty("secondaryText", true);
    m_playlistEmptyHint->setAlignment(Qt::AlignCenter);
    m_playlistEmptyHint->setWordWrap(true);
    libraryLayout->addWidget(m_playlistView, 1);

    // Keep the library visually dominant. Thumbnail/metadata/bookmarks live
    // in one collapsible inspector and stay out of the way until requested.
    m_detailsToggleButton = new QPushButton("상세 정보", library);
    m_detailsToggleButton->setObjectName("DetailsToggle");
    m_detailsToggleButton->setCheckable(true);
    m_detailsToggleButton->setFocusPolicy(Qt::StrongFocus);
    m_detailsToggleButton->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_detailsToggleButton->setToolTip("선택한 영상의 썸네일, 메모와 북마크 표시");
    libraryLayout->addWidget(m_detailsToggleButton);

    m_detailsTabs = new QTabWidget(panel);
    m_detailsTabs->setObjectName("DetailsTabs");
    m_detailsTabs->setDocumentMode(true);

    // ---- Thumbnail tab ----
    auto* thumbPage = new QWidget(m_detailsTabs);
    auto* thumbLayout = new QVBoxLayout(thumbPage);
    thumbLayout->setContentsMargins(10, 10, 10, 10);
    thumbLayout->setSpacing(8);

    m_thumbnailLabel = new ThumbnailLabel("미리보기 없음");
    m_thumbnailLabel->setObjectName("ThumbnailPreview");
    m_thumbnailLabel->setAlignment(Qt::AlignCenter);
    m_thumbnailLabel->setMinimumHeight(64);
    m_thumbnailLabel->setScaledContents(false);
    m_thumbnailLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    m_thumbnailLabel->setToolTip("더블클릭하여 크게 보기");
    thumbLayout->addWidget(m_thumbnailLabel, 1);

    auto* thumbBtnRow = new QHBoxLayout;
    thumbBtnRow->setSpacing(6);
    m_importThumbButton = new QPushButton("가져오기");
    m_importThumbButton->setIcon(Icons::icon(Icons::Image, ThemeManager::iconColor(), 18));
    m_importThumbButton->setToolTip("JPG/PNG 파일을 썸네일로 지정");
    thumbBtnRow->addWidget(m_importThumbButton);
    m_autoThumbButton = new QPushButton("장면 시트");
    m_autoThumbButton->setAccessibleName("장면 시트 열기 및 생성");
    m_autoThumbButton->setIcon(Icons::icon(Icons::AutoFixHigh, ThemeManager::iconColor(), 18));
    m_autoThumbButton->setToolTip("장면으로 이동하거나 선택한 영상들의 시트를 만듭니다");
    auto* sheetMenu = new QMenu(m_autoThumbButton);
    addSheetActions(sheetMenu);
    m_autoThumbButton->setMenu(sheetMenu);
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
    m_ratingSpinBox->setAccessibleName("선택한 영상 평점");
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
    m_memoEdit->setAccessibleName("선택한 영상 메모");
    m_memoEdit->setTabChangesFocus(true);
    m_memoEdit->setPlaceholderText("메모 / 감상…");
    metaLayout->addWidget(m_memoEdit, 1);

    auto* saveRow = new QHBoxLayout;
    m_saveStateLabel = new QLabel;
    m_saveStateLabel->setProperty("secondaryText", true);
    saveRow->addWidget(m_saveStateLabel, 1);
    m_saveButton = new QPushButton("저장");
    m_saveButton->setObjectName("AccentButton");
    m_saveButton->setIcon(Icons::icon(Icons::Save, ThemeManager::onAccent(), 18));
    m_saveButton->setToolTip("평점과 메모 저장");
    saveRow->addWidget(m_saveButton);
    metaLayout->addLayout(saveRow);
    m_detailsTabs->addTab(metaPage, "메모");

    // ---- Bookmark tab ----
    auto* bookmarkPage = new QWidget(m_detailsTabs);
    auto* bmLayout = new QVBoxLayout(bookmarkPage);
    bmLayout->setContentsMargins(10, 10, 10, 10);
    bmLayout->setSpacing(8);

    m_bookmarkList = new QListWidget;
    m_bookmarkList->setAccessibleName("선택한 영상의 북마크");
    m_bookmarkList->setToolTip("더블클릭으로 해당 위치로 이동");
    bmLayout->addWidget(m_bookmarkList, 1);
    m_bookmarkTargetLabel = new QLabel;
    m_bookmarkTargetLabel->setTextFormat(Qt::PlainText);
    m_bookmarkTargetLabel->setProperty("secondaryText", true);
    m_bookmarkTargetLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    bmLayout->addWidget(m_bookmarkTargetLabel);

    auto* bmBtnRow = new QHBoxLayout;
    bmBtnRow->setSpacing(6);
    m_addBookmarkButton = new QPushButton("재생 위치 추가");
    m_addBookmarkButton->setIcon(
        Icons::icon(Icons::BookmarkAdd, ThemeManager::iconColor(), 18));
    bmBtnRow->addWidget(m_addBookmarkButton, 1);
    m_removeBookmarkButton = new QPushButton("삭제");
    m_removeBookmarkButton->setIcon(
        Icons::icon(Icons::Delete, ThemeManager::danger(), 18));
    m_removeBookmarkButton->setToolTip("선택한 북마크 삭제");
    bmBtnRow->addWidget(m_removeBookmarkButton);
    m_removeBookmarkButton->setEnabled(false);
    connect(m_bookmarkList, &QListWidget::currentRowChanged, this, [this](int row) {
        m_removeBookmarkButton->setEnabled(row >= 0);
    });
    bmLayout->addLayout(bmBtnRow);
    m_detailsTabs->addTab(bookmarkPage, "북마크");

    librarySplitter->addWidget(m_detailsTabs);
    librarySplitter->setStretchFactor(0, 1);
    librarySplitter->setStretchFactor(1, 0);
    const auto restoreDetailsHeight = [librarySplitter] {
        const int h = QSettings().value("ui/detailsHeight", 225).toInt();
        librarySplitter->setSizes({qMax(120, librarySplitter->height() - h), qMax(1, h)});
    };
    connect(librarySplitter, &QSplitter::splitterMoved, this, [this] {
        QSettings().setValue("ui/detailsHeight", m_detailsTabs->height());
    });

    const bool detailsExpanded =
        QSettings().value("ui/detailsExpanded", false).toBool();
    m_detailsToggleButton->setChecked(detailsExpanded);
    m_detailsTabs->setVisible(detailsExpanded);
    if (detailsExpanded)
        restoreDetailsHeight();
    m_detailsToggleButton->setIcon(Icons::icon(
        detailsExpanded ? Icons::ExpandLess : Icons::ExpandMore,
        ThemeManager::iconMuted(), 20));
    connect(m_detailsToggleButton, &QPushButton::toggled,
            this, [this, restoreDetailsHeight](bool expanded) {
                m_detailsTabs->setVisible(expanded);
                if (expanded)
                    restoreDetailsHeight();
                m_detailsToggleButton->setIcon(Icons::icon(
                    expanded ? Icons::ExpandLess : Icons::ExpandMore,
                    ThemeManager::iconMuted(), 20));
                QSettings().setValue("ui/detailsExpanded", expanded);
            });

    applyPlaylistViewMode(m_playlistGridMode);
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
    m_playlistGridMode = grid;
    m_playlistView->setViewMode(grid ? QListView::IconMode : QListView::ListMode);
    m_playlistView->setResizeMode(QListView::Adjust);
    m_playlistView->setMovement(QListView::Static);
    m_playlistView->setAcceptDrops(true);
    m_playlistView->setFlow(grid ? QListView::LeftToRight : QListView::TopToBottom);
    m_playlistView->setWrapping(grid);
    m_playlistView->setSpacing(0);
    m_playlistView->setUniformItemSizes(true);
    m_playlistView->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    if (!grid)
    {
        m_playlistView->setGridSize(QSize());
        m_playlistView->setIconSize(QSize(80, 45));
    }
    updatePlaylistViewButton();
    updateLibraryLayout();
    if (m_playlistView->currentIndex().isValid())
        m_playlistView->scrollTo(m_playlistView->currentIndex());
}

void MainWindow::updatePlaylistViewButton()
{
    const QString label = m_playlistGridMode ? "목록 보기" : "그리드 보기";
    m_playlistViewButton->setIcon(Icons::icon(
        m_playlistGridMode ? Icons::ViewList : Icons::ViewModule, ThemeManager::iconColor(), 20));
    m_playlistViewButton->setToolTip(label);
    m_playlistViewButton->setAccessibleName(label);
}

void MainWindow::updateLibraryLayout()
{
    const QRect viewport = m_playlistView->viewport()->rect();
    m_playlistEmptyHint->setGeometry(viewport.adjusted(5, 5, -5, -5));
    if (m_playlistGridMode)
    {
        // A scrollbar must not change the image height and cause the
        // scrollbar to repeatedly appear and disappear at a row boundary.
        const int stableWidth = m_playlistView->maximumViewportSize().width()
                              - m_playlistView->verticalScrollBar()->sizeHint().width();
        const int columns = qMax(2, stableWidth / 138);
        // IconMode reserves space for scroll bars and rounds cell edges
        // independently. Leave a small gutter so the last column always fits.
        const int usableWidth = qMin(stableWidth, viewport.width()) - 12;
        const int cellWidth = qMax(32, usableWidth / columns);
        const int imageWidth = qBound(16, cellWidth - 16, 160);
        const int imageHeight = qRound(imageWidth * 9.0 / 16);
        const QSize grid(cellWidth, imageHeight + 2 * m_playlistView->fontMetrics().height() + 17);
        if (m_playlistView->gridSize() != grid || m_playlistView->iconSize().width() != imageWidth)
        {
            m_playlistView->setIconSize(QSize(imageWidth, imageHeight));
            m_playlistView->setGridSize(grid);
        }
    }

    const int w = m_playlistView->width();
    m_autoThumbButton->setText(w < 320 ? "시트" : "장면 시트");
    QString details = QStringLiteral("상세 정보  ·  영상을 선택하세요");
    if (m_currentItem)
        details = (m_playlistView->currentIndex().isValid()
            ? QStringLiteral("상세 정보  ·  %1") : QStringLiteral("필터로 숨겨짐  ·  %1"))
            .arg(m_currentItem->title);
    QString caption = m_detailsToggleButton->fontMetrics().elidedText(
        details, Qt::ElideMiddle, qMax(1, w - 44));
    m_detailsToggleButton->setText(caption.replace('&', "&&"));
    m_detailsToggleButton->setToolTip(details);

    const QString target = m_playingItem
        ? QStringLiteral("추가 대상  ·  %1").arg(m_playingItem->title)
        : QStringLiteral("영상을 재생하면 북마크를 추가할 수 있습니다");
    m_bookmarkTargetLabel->setText(m_bookmarkTargetLabel->fontMetrics().elidedText(
        target, Qt::ElideMiddle, qMax(1, w - 28)));
    m_bookmarkTargetLabel->setToolTip(target);
}

void MainWindow::resetLibraryFilters()
{
    m_searchEdit->clear();
    m_minRatingSpinBox->setValue(0);
    m_playlistModel->setPeopleFilter({});
    QSettings().remove("filter/people");
    QSettings().remove("filter/unclassified");
}

void MainWindow::jumpToPlayingItem()
{
    if (!m_playingItem)
        return;
    const int id = m_playingItem->id;
    if (m_playlistModel->rowForId(id) < 0)
        resetLibraryFilters();
    if (!selectPlaylistItem(id))
        return;
    m_playlistView->scrollTo(m_playlistView->currentIndex(), QAbstractItemView::PositionAtCenter);
    m_playlistView->setFocus(Qt::ShortcutFocusReason);
}

void MainWindow::updateSaveState()
{
    m_saveStateLabel->setText(!m_currentItem ? "선택한 영상 없음"
                              : m_metaDirty ? "전환·종료 시 자동 저장" : "저장됨");
}

void MainWindow::refreshLibraryUi()
{
    const int visible = m_playlistModel->rowCount();
    const int total = m_playlistModel->totalItemCount();
    const bool byPerson = m_playlistModel->hasPeopleFilter();
    const bool filtered = !m_searchEdit->text().isEmpty() || m_minRatingSpinBox->value() != 0 || byPerson;
    m_peopleFilterButton->setVisible(byPerson);
    if (byPerson)
    {
        const auto& people = m_playlistModel->peopleFilter();
        const QString summary = people.size() == 1
            ? m_peopleFilterButton->fontMetrics().elidedText(people.front(), Qt::ElideRight, 150)
            : tr("%1명 모두 포함").arg(people.size());
        m_peopleFilterButton->setText(m_playlistModel->unclassifiedOnly()
            ? tr("인물 · 미분류만 보기  ›") : tr("인물 · %1  ›").arg(summary));
        m_peopleFilterButton->setToolTip(people.isEmpty() ? tr("인물 필터 변경") : people.join(", "));
    }
    m_filterResetButton->setEnabled(filtered);
    m_playlistCountLabel->setText(QStringLiteral("%1 / %2").arg(visible).arg(total));
    const QString count = QStringLiteral("표시 %1개 / 전체 %2개").arg(visible).arg(total);
    m_playlistCountLabel->setToolTip(count);
    m_playlistCountLabel->setAccessibleName(count);
    m_playlistEmptyHint->setText(total == 0
        ? "재생목록이 비어 있습니다\n+ 버튼으로 추가하거나 영상을 끌어 놓으세요"
        : "조건에 맞는 영상이 없습니다\n검색어를 바꾸거나 필터를 모두 해제하세요");
    m_playlistEmptyHint->setVisible(visible == 0);

    const bool canRemove = !m_importJob && m_playlistView->selectionModel()->hasSelection();
    m_removeButton->setEnabled(canRemove);
    m_actRemoveSelected->setEnabled(canRemove);
    m_clearPlaylistButton->setEnabled(!m_importJob && total > 0);
    m_jumpToPlayingButton->setEnabled(m_playingItem.has_value());
    const bool playingHidden = m_playingItem && filtered
        && m_playlistModel->rowForId(m_playingItem->id) < 0;
    m_jumpToPlayingButton->setToolTip(playingHidden
        ? "필터를 모두 해제하고 재생 중인 영상으로 이동" : "재생 중인 영상으로 이동");

    // A filter can hide an edited row. Keep its draft until the next
    // selection flushes it, but do not expose the hidden row for editing.
    const bool selected = m_currentItem && m_playlistView->currentIndex().isValid()
        && m_playlistView->currentIndex().data(static_cast<int>(PlaylistModel::MediaRole::Id)).toInt()
           == m_currentItem->id;
    if (!m_currentItem)
    {
        m_metaDirty = false;
        m_metaDirtyForId = 0;
        m_ratingSpinBox->setValue(0);
        m_memoEdit->clear();
        m_bookmarkList->clear();
        updateThumbnailDisplay({});
    }
    m_detailsTabs->setEnabled(selected || m_playingItem.has_value());
    m_detailsTabs->widget(0)->setEnabled(selected);
    m_detailsTabs->widget(1)->setEnabled(selected);
    m_bookmarkList->setEnabled(selected);
    m_removeBookmarkButton->setEnabled(selected && m_bookmarkList->currentRow() >= 0);
    m_actSaveMeta->setEnabled(selected);
    m_actAddBookmark->setEnabled(m_playingItem.has_value());
    m_addBookmarkButton->setEnabled(m_playingItem.has_value());
    QString tip = m_playingItem
        ? QStringLiteral("재생 위치를 %1에 추가").arg(m_playingItem->title)
        : QStringLiteral("재생 중인 영상에 북마크 추가");
    if (!m_actAddBookmark->shortcut().isEmpty())
        tip += QStringLiteral(" (%1)").arg(m_actAddBookmark->shortcut().toString(QKeySequence::NativeText));
    m_addBookmarkButton->setToolTip(tip);
    m_addBookmarkButton->setAccessibleName(tip);
    updateSaveState();
    updateLibraryLayout();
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
    buildWelcomePanel();
    layout->addWidget(m_mpvWidget, 1);

    m_controlsBar = buildControlsBar();
    layout->addWidget(m_controlsBar);

    return panel;
}

void MainWindow::buildWelcomePanel()
{
    // Keep drop and mouse handling on the video surface. The two buttons
    // remain reachable with Tab, even when the library is collapsed.
    auto* center = new QVBoxLayout(m_mpvWidget);
    center->setSizeConstraint(QLayout::SetNoConstraint);
    center->setContentsMargins(4, 4, 4, 4);
    m_welcomePanel = new QWidget(m_mpvWidget);
    m_welcomePanel->setObjectName("WelcomePanel");
    center->addWidget(m_welcomePanel, 0, Qt::AlignCenter);
    auto* contents = new QVBoxLayout(m_welcomePanel);
    contents->setContentsMargins(0, 0, 0, 0);
    contents->setSpacing(12);
    auto* title = new QLabel("영상을 여기에 끌어다 놓으세요");
    title->setObjectName("WelcomeTitle");
    contents->addWidget(title, 0, Qt::AlignCenter);

    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(10);
    m_welcomeOpen = new QPushButton("파일 열기");
    m_welcomeOpen->setObjectName("WelcomeOpen");
    m_welcomeFolder = new QPushButton("폴더 추가");
    m_welcomeFolder->setObjectName("WelcomeFolder");
    for (auto* button : {m_welcomeOpen, m_welcomeFolder})
    {
        button->setMinimumSize(110, 36);
        button->setCursor(Qt::PointingHandCursor);
        buttons->addWidget(button);
    }
    contents->addLayout(buttons);
    m_welcomeHint = new QLabel;
    m_welcomeHint->setObjectName("WelcomeHint");
    m_welcomeHint->setAlignment(Qt::AlignCenter);
    contents->addWidget(m_welcomeHint);
    connect(m_welcomeOpen, &QPushButton::clicked, this, [this] { chooseFiles(true); });
    connect(m_welcomeFolder, &QPushButton::clicked, this, &MainWindow::onAddFolder);
}

void MainWindow::refreshShortcutHints()
{
    const auto hint = [](QWidget* widget, const QString& label,
                         std::initializer_list<QAction*> actions) {
        QStringList keys;
        for (auto* action : actions)
            if (action && !action->shortcut().isEmpty())
                keys << action->shortcut().toString(QKeySequence::NativeText);
        widget->setToolTip(keys.isEmpty() ? label : label + " (" + keys.join(" / ") + ")");
    };
    const auto open = m_actOpenFiles->shortcut().toString(QKeySequence::NativeText);
    m_welcomeHint->setText(open.isEmpty() ? tr("파일을 열면 바로 재생합니다")
                                           : tr("%1  ·  파일 열기 및 재생").arg(open));
    hint(m_welcomeOpen, "첫 번째 영상 바로 재생", {m_actOpenFiles});
    hint(m_welcomeFolder, "하위 폴더까지 재생목록에 추가", {m_actAddFolder});
    hint(m_searchEdit, "제목 검색", {m_actFindPlaylist});
    hint(m_addButton, "재생목록에 파일 추가", {m_actAddFiles});
    hint(m_addFolderButton, "하위 폴더까지 재생목록에 추가", {m_actAddFolder});
    hint(m_removeButton, "선택 항목 삭제", {m_actRemoveSelected});
    hint(m_saveButton, "평점과 메모 저장", {m_actSaveMeta});
    hint(m_prevButton, "이전 영상", {m_actPrevious});
    hint(m_nextButton, "다음 영상", {m_actNext});
    hint(m_playPauseButton, "재생 / 일시정지", {m_actPlayPause});
    hint(m_stopButton, "정지", {m_actStop});
    hint(m_volumeSlider, "볼륨 조절", {m_actVolumeUp, m_actVolumeDown});
    hint(m_speedCombo, "재생 속도 조절", {m_actSpeedUp, m_actSpeedDown});
    hint(m_speedButton, "재생 속도 조절", {m_actSpeedUp, m_actSpeedDown});
    hint(m_frameBackButton, "이전 프레임", {m_actFrameBackStep});
    hint(m_frameFwdButton, "다음 프레임", {m_actFrameStep});
    hint(m_abAButton, "구간 시작 A 설정", {m_actSetPointA});
    hint(m_abBButton, "구간 끝 B 설정", {m_actSetPointB});
    hint(m_abClearButton, "A-B 구간 해제", {m_actClearAB});
    hint(m_screenshotButton, "현재 프레임을 썸네일로 저장", {m_actScreenshot});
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
    // A resize event collapses optional controls at narrow widths. Let the
    // layout shrink first, even while the full set of buttons is visible.
    bar->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);

    auto* vl = new QVBoxLayout(bar);
    vl->setContentsMargins(10, 8, 10, 10);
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
    m_seekSlider->setAccessibleName(tr("재생 위치"));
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
    row->setSpacing(4);

    // Left group: mute toggle + volume slider
    m_volumeButton = makeIconButton(Icons::VolumeUp, "음소거", 32, 18, kIcon);
    m_volumeButton->setFocusPolicy(Qt::TabFocus);
    row->addWidget(m_volumeButton);

    m_volumeSlider = new QSlider(Qt::Horizontal);
    m_volumeSlider->setRange(0, 100);
    // Older settings saved zero while muted. Honour that mute on migration.
    const QSettings settings;
    const int saved = qBound(0, settings.value("playback/volume", 80).toInt(), 100);
    m_lastVolume = saved > 0 ? saved : 80;
    const bool muted = settings.value("playback/muted", saved == 0).toBool();
    m_volumeSlider->setValue(muted ? 0 : m_lastVolume);
    m_volumeSlider->setFixedWidth(84);
    m_volumeSlider->setAccessibleName(tr("볼륨"));
    m_volumeSlider->setFocusPolicy(Qt::NoFocus);
    row->addWidget(m_volumeSlider);
    m_volumeLabel = new QLabel;
    m_volumeLabel->setObjectName("VolumeLabel");
    m_volumeLabel->setAlignment(Qt::AlignCenter);
    m_volumeLabel->setFixedWidth(42);
    row->addWidget(m_volumeLabel);
    updateVolumeDisplay();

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
        btn->setFocusPolicy(Qt::TabFocus);
        row->addWidget(btn);
    }

    row->addStretch();

    m_speedButton = new QPushButton;
    m_speedButton->setObjectName("SpeedButton");
    m_speedButton->setProperty("iconButton", true);
    m_speedButton->setFocusPolicy(Qt::TabFocus);
    m_speedButton->setFixedSize(56, 36);
    m_speedButton->setCursor(Qt::PointingHandCursor);
    m_speedButton->setToolTip(tr("재생 속도"));
    row->addWidget(m_speedButton);

    m_quickRepeatButton = makeIconButton(Icons::Repeat, tr("반복 모드"), 36, 20);
    m_quickRepeatButton->setFocusPolicy(Qt::TabFocus);
    connect(m_quickRepeatButton, &QPushButton::clicked, this, &MainWindow::onRepeatClicked);
    row->addWidget(m_quickRepeatButton);

    // ---- Overflow playback-tools panel ----
    m_moreButton = makeIconButton(Icons::MoreHoriz, "재생 도구", 40, 24, kIcon);
    m_moreButton->setObjectName("MoreButton");
    m_moreButton->setFocusPolicy(Qt::TabFocus);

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
        button->setFocusPolicy(Qt::StrongFocus);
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
    m_speedCombo->setAccessibleName(tr("재생 속도"));
    // The compact picker and +/- shortcuts share the tools panel's model.
    auto* speedMenu = new QMenu(m_speedButton);
    auto* speeds = new QActionGroup(speedMenu);
    for (int i = 0; i < m_speedCombo->count(); ++i)
    {
        auto* choice = speedMenu->addAction(m_speedCombo->itemText(i));
        choice->setCheckable(true);
        speeds->addAction(choice);
        choice->setChecked(i == m_speedCombo->currentIndex());
        connect(choice, &QAction::triggered, this, [this, i] {
            m_speedCombo->setCurrentIndex(i);
        });
    }
    connect(m_speedCombo, &QComboBox::currentIndexChanged, speeds,
            [speeds](int index) {
                if (auto* choice = speeds->actions().value(index))
                    choice->setChecked(true);
            });
    m_speedButton->setMenu(speedMenu);
    m_speedButton->setText(m_speedCombo->currentText());
    m_speedButton->setAccessibleName(tr("재생 속도 %1").arg(m_speedCombo->currentText()));
    settingsRow->addWidget(new QLabel("속도", toolsPanel));
    settingsRow->addWidget(m_speedCombo, 1);

    // Item order matches MpvPlayerWidget::UpscaleMode exactly.
    m_upscaleCombo = new QComboBox(toolsPanel);
    m_upscaleCombo->setAccessibleName(tr("업스케일"));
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
    connect(toolsMenu, &QMenu::aboutToShow, this, [this, toolsMenu] {
        QTimer::singleShot(0, toolsMenu, [this, toolsMenu] {
            if (toolsMenu->isVisible())
                m_speedCombo->setFocus(Qt::PopupFocusReason);
        });
    });
    row->addWidget(m_moreButton);

    m_miniButton = makeIconButton(Icons::PictureInPicture, tr("미니 플레이어"), 36, 20);
    m_miniButton->setFocusPolicy(Qt::TabFocus);
    connect(m_miniButton, &QPushButton::clicked, this, [this] {
        m_actMiniPlayer->trigger();
    });
    row->addWidget(m_miniButton);

    m_fullscreenButton = makeIconButton(Icons::Fullscreen, tr("전체화면"), 36, 24);
    m_fullscreenButton->setFocusPolicy(Qt::TabFocus);
    connect(m_fullscreenButton, &QPushButton::clicked, this, [this] {
        m_actToggleFullscreen->trigger();
    });
    row->addWidget(m_fullscreenButton);

    vl->addLayout(row);

    return bar;
}

void MainWindow::updateTransportLayout()
{
    const int width = m_controlsBar->width();
    // Keep transport and the return-to-window button even at 360px. The
    // tools panel still offers speed and repeat when the shortcuts fold.
    m_volumeSlider->setVisible(!m_miniMode && width >= 600);
    m_volumeLabel->setVisible(width >= 400);
    m_speedButton->setVisible(width >= 510);
    m_quickRepeatButton->setVisible(width >= 510);
    m_miniButton->setVisible(m_miniMode || width >= 440);
    m_fullscreenButton->setVisible(!m_miniMode || width >= 440);
}

void MainWindow::updateModeButtons()
{
    auto describe = [](QPushButton* button, char16_t glyph, QString text,
                       const QAction* action) {
        button->setIcon(Icons::icon(glyph, ThemeManager::iconColor(), button->iconSize().width()));
        button->setAccessibleName(text);
        if (!action->shortcut().isEmpty())
            text += QStringLiteral(" (%1)").arg(action->shortcut().toString(QKeySequence::NativeText));
        button->setToolTip(text);
    };
    if (isFullScreen())
        describe(m_fullscreenButton, Icons::FullscreenExit, tr("창으로 복귀"), m_actExitFullscreen);
    else
        describe(m_fullscreenButton, Icons::Fullscreen, tr("전체화면"), m_actToggleFullscreen);
    if (m_miniMode)
        describe(m_miniButton, Icons::OpenInNew, tr("창으로 복귀"), m_actExitFullscreen);
    else
        describe(m_miniButton, Icons::PictureInPicture, tr("미니 플레이어"), m_actMiniPlayer);
    updateTransportLayout();
}

void MainWindow::updateVolumeDisplay()
{
    const int level = m_volumeSlider->value();
    const char16_t glyph = level == 0 ? Icons::VolumeOff
                           : level < 50 ? Icons::VolumeDown : Icons::VolumeUp;
    m_volumeButton->setIcon(Icons::icon(glyph, ThemeManager::iconColor(), 18));
    const QString tip = level == 0 ? tr("음소거 해제 (%1%)").arg(m_lastVolume)
                                   : tr("음소거");
    m_volumeButton->setToolTip(tip);
    m_volumeButton->setAccessibleName(tip);
    m_volumeLabel->setText(QStringLiteral("%1%").arg(level));
}

// ============================================================
// Signal / slot wiring
// ============================================================

void MainWindow::setupConnections()
{
    // ---- Playlist management ----
    connect(m_playlistModel, &QAbstractItemModel::modelReset, this, [this] {
        m_shufflePlayed.clear();
        // Model resets clear the view's selection. Restore it by stable id
        // after filtering or importing, without flushing the open editor.
        if (m_currentItem)
        {
            const int row = m_playlistModel->rowForId(m_currentItem->id);
            if (row >= 0)
            {
                const QSignalBlocker blocker(m_playlistView->selectionModel());
                m_playlistView->setCurrentIndex(m_playlistModel->index(row));
            }
        }
        refreshLibraryUi();
    });
    connect(m_playlistView->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, [this] {
                const bool canRemove = !m_importJob && m_playlistView->selectionModel()->hasSelection();
                m_removeButton->setEnabled(canRemove);
                m_actRemoveSelected->setEnabled(canRemove);
            });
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
    const auto markEdited = [this] {
        if (!m_suppressMetaDirty && m_currentItem.has_value() && !m_metaDirty)
        {
            m_metaDirty      = true;
            m_metaDirtyForId = m_currentItem->id;
            updateSaveState();
        }
    };
    connect(m_ratingSpinBox, &QSpinBox::valueChanged, this, markEdited);
    connect(m_memoEdit, &QTextEdit::textChanged, this, markEdited);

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
    // Preserve the last audible level independently of the mute flag.
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int v) {
        m_mpvWidget->setVolume(v);
        if (v > 0)
            m_lastVolume = v;
        QSettings settings;
        settings.setValue("playback/volume", m_lastVolume);
        settings.setValue("playback/muted", v == 0);
        updateVolumeDisplay();
        showPlaybackNotice(v == 0 ? tr("음소거") : tr("볼륨 %1%").arg(v));
    });

    // Mute toggle: 0 ↔ last non-zero level.
    connect(m_volumeButton, &QPushButton::clicked, this, [this] {
        if (m_volumeSlider->value() > 0)
            m_volumeSlider->setValue(0);
        else
            m_volumeSlider->setValue(m_lastVolume);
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

    // 썸네일 영역 더블클릭으로 대표 이미지 확대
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

    connect(m_mpvWidget, &MpvPlayerWidget::videoInfoChanged, this, [this] {
        if (m_showVideoInfo->isChecked())
            updateFsTitle();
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

    QString detail = titlesPreview.join('\n');
    if (idsToRemove.size() > titlesPreview.size())
        detail += QString("\n… 외 %1개").arg(idsToRemove.size() - titlesPreview.size());

    const auto ans = QMessageBox::question(
        this, "삭제 확인",
        QString("선택한 %1개 항목을 재생목록에서 삭제할까요?\n\n%2\n\n"
                "저장된 평점, 메모, 북마크와 이어보기 정보도 삭제됩니다.\n"
                "원본 영상 파일은 삭제되지 않습니다.")
            .arg(idsToRemove.size()).arg(detail),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (ans == QMessageBox::Yes)
        removeEntries(idsToRemove, false);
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

    removeEntries({}, true);
}

void MainWindow::removeEntries(const QList<int>& ids, bool all)
{
    if (m_importJob || !flushPendingMetaEdits())
        return;

    const auto removing = [&](int id) { return all || ids.contains(id); };
    const int count = all ? m_playlistModel->totalItemCount() : int(ids.size());
    const int selected = m_currentItem && removing(m_currentItem->id) ? m_currentItem->id : 0;
    const int last = QSettings().value("playback/lastPlayedId", 0).toInt();
    const bool stop = all || (m_playingItem && removing(m_playingItem->id))
                          || (m_loadingItem && removing(m_loadingItem->id));
    if (stop)
        saveCurrentResumePos();

    if (!(all ? m_db.clearPlaylist() : m_db.removeMediaFiles(ids)))
    {
        QMessageBox::warning(this, "삭제 실패", "재생목록을 변경하지 못했습니다. 다시 시도하세요.");
        return;
    }

    if (m_indexSheetJob && removing(m_indexSheetMediaId))
        cancelAutoThumbnailJob();
    if (stop)
    {
        ++m_playbackRevision;
        m_mpvWidget->stop();
        clearPlaybackState();
    }
    if (selected || all)
    {
        m_currentItem.reset();
        m_metaDirty = false;
        m_metaDirtyForId = 0;
        m_ratingSpinBox->setValue(0);
        m_memoEdit->clear();
        m_bookmarkList->clear();
        updateThumbnailDisplay({});
    }
    if (removing(last))
        QSettings().remove("playback/lastPlayedId");
    refreshPlaylist();
    offerUndo(count, selected, removing(last) ? last : 0);
}

void MainWindow::offerUndo(int count, int selection, int lastPlayed)
{
    if (!m_undoRemovalButton)
    {
        m_undoRemovalButton = new QPushButton(statusBar());
        m_undoRemovalButton->setObjectName("UndoRemoval");
        statusBar()->addPermanentWidget(m_undoRemovalButton);
        m_undoTimeout = new QTimer(this);
        m_undoTimeout->setSingleShot(true);
        connect(m_undoTimeout, &QTimer::timeout, this, [this] {
            m_undoRemovalButton->hide();
            m_db.discardRemoval();
        });
        connect(m_undoRemovalButton, &QPushButton::clicked, this, [this] {
            if (!m_db.undoRemoval())
            {
                statusBar()->showMessage("복원할 수 없습니다. 같은 파일을 다시 추가했는지 확인하세요.", 5000);
                return;
            }
            m_undoTimeout->stop();
            m_undoRemovalButton->hide();
            QSettings settings;
            if (m_undoLastPlayed > 0 && !settings.contains("playback/lastPlayedId"))
                settings.setValue("playback/lastPlayedId", m_undoLastPlayed);
            refreshPlaylist();
            if (!m_currentItem && m_undoSelection > 0)
                (void)selectPlaylistItem(m_undoSelection);
            statusBar()->showMessage("재생목록과 저장된 정보를 복원했습니다.", 3500);
        });
    }
    m_undoSelection = selection;
    m_undoLastPlayed = lastPlayed;
    m_undoRemovalButton->setText(QStringLiteral("%1개 삭제 취소").arg(count));
    m_undoRemovalButton->setToolTip("15초 동안 마지막 삭제를 되돌릴 수 있습니다.");
    m_undoRemovalButton->show();
    m_undoTimeout->start(15000);
    statusBar()->showMessage(QStringLiteral("재생목록에서 %1개를 삭제했습니다.").arg(count), 4500);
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
    refreshLibraryUi();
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
        QMessageBox::information(this, "선택한 영상 없음",
            "먼저 재생목록에서 영상을 선택하세요.");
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
    updateSaveState();
    statusBar()->showMessage("평점과 메모를 저장했습니다", 2500);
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
    const QString title = m_playingItem->title;
    const double pos = viewingPosition();

    // The note is optional, but Cancel means the entire add operation was
    // cancelled—not "add a bookmark with an empty note".
    bool accepted = false;
    const QString note = QInputDialog::getText(
        this, "북마크 추가",
        QStringLiteral("추가할 영상  ·  %1\n%2 위치에 남길 메모 (선택)")
            .arg(fontMetrics().elidedText(title, Qt::ElideMiddle, 400), formatTime(pos)),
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
        QStringLiteral("북마크 추가  ·  %1  ·  %2").arg(formatTime(pos), title), 3500);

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

    // Preserve the settings key for users who already remapped Escape.
    m_actExitFullscreen = make(
        "exitFullscreen", "전체화면 또는 미니 플레이어 종료",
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
    m_actOpenFiles = make(
        "openFiles", "파일 열기…", QKeySequence::Open,
        [this] { chooseFiles(true); });
    m_actAddFiles = make(
        "addFiles", "재생목록에 파일 추가…", QKeySequence{},
        &MainWindow::onAddFiles);

    m_actAddFolder = make(
        "addFolder", "폴더 추가 (재귀)…",
        QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O),
        &MainWindow::onAddFolder);

    m_actFindPlaylist = make(
        "findPlaylist", "재생목록 검색", QKeySequence::Find, [this] {
            if (isFullScreen())
                onExitFullscreen();
            if (m_miniMode)
                onToggleMiniPlayer(false);
            onToggleSidePanel(true);
            m_searchEdit->setFocus(Qt::ShortcutFocusReason);
            m_searchEdit->selectAll();
        });

    m_actRemoveSelected = make(
        "removeSelected", "선택 항목 삭제",
        QKeySequence(Qt::Key_Delete),
        &MainWindow::onRemoveSelected);

    // ---- Metadata / tools ----
    m_actSaveMeta = make(
        "saveMeta", "평점과 메모 저장",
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
    fileMenu->addAction(m_actOpenFiles);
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
    viewMenu->addAction(m_actFindPlaylist);
    viewMenu->addSeparator();
    viewMenu->addAction(m_actAlwaysOnTop);
    viewMenu->addAction(m_actMiniPlayer);
    viewMenu->addAction(m_actToggleFullscreen);
    viewMenu->addSeparator();
    m_showVideoInfo = viewMenu->addAction(tr("제목에 영상 정보 표시"));
    m_showVideoInfo->setCheckable(true);
    m_showVideoInfo->setChecked(QSettings().value("ui/showVideoInfo", false).toBool());
    connect(m_showVideoInfo, &QAction::toggled, this, [this](bool enabled) {
        QSettings().setValue("ui/showVideoInfo", enabled);
        updateFsTitle();
    });

    // --- 도구 ---
    auto* toolsMenu = mb->addMenu("도구(&T)");
    toolsMenu->addAction(m_actSaveMeta);
    toolsMenu->addAction(m_actScreenshot);
    auto* frameMenu = toolsMenu->addMenu("현재 프레임");
    frameMenu->addAction("PNG로 저장…", this, [this] { startCapture(CaptureAction::Save); });
    frameMenu->addAction("클립보드에 복사", this, [this] { startCapture(CaptureAction::Copy); });
    frameMenu->addSeparator();
    frameMenu->addAction("ImageEditor에서 편집", this, [this] { startCapture(CaptureAction::Edit); });
    frameMenu->addAction("ImageEditor 실행 파일 선택…", this, &MainWindow::configureImageEditor);
    addSheetActions(toolsMenu->addMenu("장면 시트"));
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

    // Previous releases saved every shortcut, including unchanged defaults.
    // Transfer the old default Open gesture but retain any custom Add binding.
    if (!s.contains("openFiles") &&
        QKeySequence::fromString(s.value("addFiles").toString(), QKeySequence::PortableText)
            == QKeySequence(QKeySequence::Open))
        s.remove("addFiles");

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
    if (m_mpvWidget->hasFile())
    {
        m_mpvWidget->seekRelative(-5.0);
        showPlaybackNotice(tr("5초 뒤로"));
    }
}

void MainWindow::onSeekForward()
{
    if (m_mpvWidget->hasFile())
    {
        m_mpvWidget->seekRelative(+5.0);
        showPlaybackNotice(tr("5초 앞으로"));
    }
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
    dlg.setUpscaleMode(m_upscaleCombo->currentIndex());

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
        refreshShortcutHints();

        // Pull general-tab values out of the dialog and apply +
        // persist. setNisSharpness re-applies the profile immediately
        // when NIS is the active mode; otherwise it just stores the
        // value for the next time NIS is selected.
        const double sharp = dlg.nisSharpness();
        m_mpvWidget->setNisSharpness(sharp);
        m_upscaleCombo->setCurrentIndex(dlg.upscaleMode());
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
        refreshLibraryUi();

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
    updateModeButtons();

    // Position the floating overlays now that the window has full-screen geometry.
    positionFsControlsBar();
    positionFsTitle();

    // Mouse-move auto-show/hide is handled by the app-wide event filter
    // installed once in the constructor; nothing to install here.
}

void MainWindow::onExitFullscreen()
{
    if (m_miniMode)
    {
        onToggleMiniPlayer(false);
        return;
    }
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
    updateModeButtons();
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
        updateModeButtons();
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
    updateModeButtons();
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
    showPlaybackNotice(m_repeatButton->text());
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
    m_quickRepeatButton->setIcon(m_repeatButton->icon());
    if (m_actToggleRepeat && !m_actToggleRepeat->shortcut().isEmpty())
        m_repeatButton->setToolTip(m_repeatButton->toolTip() + " (" +
            m_actToggleRepeat->shortcut().toString(QKeySequence::NativeText) + ")");
    m_quickRepeatButton->setToolTip(m_repeatButton->toolTip());
    m_quickRepeatButton->setAccessibleName(m_repeatButton->text());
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
    m_speedButton->setText(m_speedCombo->currentText());
    const QString text = tr("재생 속도 %1").arg(m_speedCombo->currentText());
    m_speedButton->setAccessibleName(text);
    showPlaybackNotice(text);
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
    showPlaybackNotice(tr("구간 시작 A  %1").arg(formatTime(*m_pointA)));
}

void MainWindow::onSetPointB()
{
    if (!m_mpvWidget->hasFile())
        return;
    const double pos = m_mpvWidget->position();
    // Guard against a too-tight loop (B must lead A by >0.2s).
    if (m_pointA.has_value() && pos <= *m_pointA + 0.2)
    {
        showPlaybackNotice(tr("B는 A보다 0.2초 이상 뒤에 설정하세요"));
        return;
    }
    m_pointB = pos;
    updateABButtons();
    showPlaybackNotice(m_pointA
        ? tr("구간 반복  %1 – %2").arg(formatTime(*m_pointA), formatTime(*m_pointB))
        : tr("구간 끝 B  %1").arg(formatTime(*m_pointB)));
}

void MainWindow::onClearAB()
{
    m_pointA.reset();
    m_pointB.reset();
    updateABButtons();
    showPlaybackNotice(tr("A–B 구간 반복 해제"));
}

void MainWindow::updateABButtons()
{
    const QColor off = ThemeManager::iconColor();
    const QColor on  = ThemeManager::accent();   // accent — point armed

    m_abAButton->setIcon(
        Icons::icon(Icons::Flag, m_pointA.has_value() ? on : off, 20));
    m_abBButton->setIcon(
        Icons::icon(Icons::Flag, m_pointB.has_value() ? on : off, 20));
    m_abAButton->setText(m_pointA ? tr("A  %1").arg(formatTime(*m_pointA)) : tr("시작 A"));
    m_abBButton->setText(m_pointB ? tr("B  %1").arg(formatTime(*m_pointB)) : tr("끝 B"));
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
    m_jumpToPlayingButton->setIcon(Icons::icon(Icons::MyLocation, normal, 20));
    m_playlistMoreButton->setIcon(Icons::icon(Icons::MoreHoriz, normal, 20));
    updatePlaylistViewButton();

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

    // ---- Dynamic-state icons — re-render via their updaters ----
    updateModeButtons();
    updateVolumeDisplay();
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
    else if (m_playlistModel->rowCount() > 0)
        playItemAtRow(0);
    else if (!m_importJob && !m_loadingItem)
        chooseFiles(true);
}

void MainWindow::onPlayPrevious()
{
    const int row = adjacentPlaylistRow(false);
    if (row >= 0)
        playItemAtRow(row);
}

void MainWindow::onPlayNext()
{
    if (m_shuffleAction->isChecked())
    {
        playShuffled();
        return;
    }
    const int row = adjacentPlaylistRow(true);
    if (row >= 0)
        playItemAtRow(row);
    else if (m_repeatMode == RepeatMode::All && m_playlistModel->rowCount() > 0)
        playItemAtRow(0);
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
    return m_mpvWidget->position();
}

void MainWindow::clearPlaybackState(bool keepLoop)
{
    m_welcomePanel->show();
    m_playbackPath.clear();
    m_retryPath.clear();
    m_playbackErrorPanel->hide();
    m_playbackNotice->hide();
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
    refreshLibraryUi();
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
    ++m_playbackRevision;
    saveCurrentResumePos();
    m_mpvWidget->stop();
    clearPlaybackState();
}

void MainWindow::requestPlayback(QString path, std::optional<MediaItem> item,
                                 double resumeAt)
{
    ++m_playbackRevision;
    const bool sameItem = item && m_playingItem && item->id == m_playingItem->id;
    clearPlaybackState(sameItem);
    m_welcomePanel->hide();
    m_playbackPath = path;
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
    refreshLibraryUi();
    if (m_playingItem)
    {
        m_playlistModel->setPlaybackState(m_playingItem->id, 0.0);
        if (m_shuffleAction->isChecked())
            m_shufflePlayed.insert(m_playingItem->id);
        if (!m_db.incrementPlayCount(m_playingItem->id))
            statusBar()->showMessage(tr("재생 횟수를 저장하지 못했습니다."), 3500);
        QSettings().setValue("playback/lastPlayedId", m_playingItem->id);
    }
    updateFsTitle();
    refreshSeekPreviewSheet();
    applyVideoAdjustments();
    const double seekTo = std::exchange(m_pendingResumePos, 0.0);
    if (seekTo > 0.0)
        m_mpvWidget->seek(seekTo);
}

void MainWindow::onFileFailed(const QString& reason)
{
    const QString path = m_playbackPath;
    m_retryPosition = m_pendingResumePos > 0.0 ? m_pendingResumePos : m_seekSlider->value();
    clearPlaybackState();
    statusBar()->showMessage(tr("영상 재생 실패 (%1)").arg(reason), 6000);
    if (path.isEmpty())
        return;
    m_retryPath = path;
    if (m_welcomePanel)
        m_welcomePanel->hide();
    QString detail = reason;
    if (reason == QStringLiteral("loading failed"))
        detail = tr("파일 위치와 접근 권한을 확인하세요");
    else if (reason == QStringLiteral("unrecognized file format"))
        detail = tr("지원하지 않는 파일 형식입니다");
    else if (reason == QStringLiteral("no audio or video data played"))
        detail = tr("재생할 수 있는 영상이나 오디오가 없습니다");
    m_playbackErrorMessage->setToolTip(
        QStringLiteral("%1 · %2").arg(QFileInfo(path).fileName(), detail));
    m_playbackErrorPanel->show();
    positionPlaybackOverlays();
}

void MainWindow::onPositionChanged(double seconds)
{
    // A-B repeat: once both endpoints are armed, loop back to A whenever
    // playback reaches B or somehow lands before A. Done before the
    // slider update so the handle doesn't visibly overshoot past B.
    // Skipped while the user is actively dragging the seek slider.
    if (!m_userSeeking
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
    m_playPauseButton->setAccessibleName(paused ? tr("재생") : tr("일시정지"));
}

void MainWindow::onFileEnded()
{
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

    if (m_playingItem)
    {
        if (m_repeatMode == RepeatMode::One)
            requestPlayback(m_playingItem->filePath, m_playingItem);
        else
            onPlayNext();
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
    if (!m_mpvWidget->hasFile())
        return;
    // With tracking disabled, sliderReleased can precede valueChanged.
    const double target = m_seekSlider->sliderPosition();
    m_mpvWidget->seek(target);
    showPlaybackNotice(tr("이동  %1").arg(formatTime(target)));
}

// ============================================================
// Event filter — double-click on thumbnail label = import image
// ============================================================

bool MainWindow::eventFilter(QObject* obj, QEvent* event)
{
    if (obj == m_controlsBar && event->type() == QEvent::Resize)
        updateTransportLayout();
    if ((obj == m_mpvWidget || obj == m_playerContainer || obj == m_rightPanel)
        && (event->type() == QEvent::Resize || event->type() == QEvent::Move))
        positionPlaybackOverlays();

    if (obj == m_mpvWidget && event->type() == QEvent::MouseButtonPress)
        setFocus(Qt::MouseFocusReason);

    // Menu panels built with QWidgetAction do not get the usual action-by-
    // action keyboard navigation. Keep Tab inside the open tools panel.
    if (m_moreButton && (event->type() == QEvent::KeyPress
                         || event->type() == QEvent::ShortcutOverride))
    {
        auto* key = static_cast<QKeyEvent*>(event);
        auto* menu = m_moreButton->menu();
        if (menu && QApplication::activePopupWidget() == menu
            && (key->key() == Qt::Key_Tab || key->key() == Qt::Key_Backtab))
        {
            if (event->type() == QEvent::KeyPress)
            {
                const QList<QWidget*> items{ m_speedCombo, m_upscaleCombo,
                    m_frameBackButton, m_frameFwdButton, m_abAButton, m_abBButton,
                    m_abClearButton, m_repeatButton, m_screenshotButton };
                const bool back = key->key() == Qt::Key_Backtab
                               || key->modifiers().testFlag(Qt::ShiftModifier);
                auto index = items.indexOf(QApplication::focusWidget());
                for (auto count = items.size(); count > 0; --count)
                {
                    index = (index + (back ? -1 : 1) + items.size()) % items.size();
                    if (items[index]->isEnabled() && items[index]->isVisible())
                    {
                        items[index]->setFocus(back ? Qt::BacktabFocusReason : Qt::TabFocusReason);
                        break;
                    }
                }
            }
            key->accept();
            return true;
        }
        // A focused button takes priority over Space/Return window shortcuts.
        auto* button = qobject_cast<QPushButton*>(obj);
        if (button && button->hasFocus()
            && (m_controlsBar->isAncestorOf(button)
                || m_welcomePanel->isAncestorOf(button)
                || (menu && menu->isAncestorOf(button))
                || m_playbackErrorPanel->isAncestorOf(button))
            && key->modifiers() == Qt::NoModifier
            && (key->key() == Qt::Key_Space || key->key() == Qt::Key_Return
                || key->key() == Qt::Key_Enter))
        {
            key->accept();
            if (event->type() == QEvent::KeyPress && !key->isAutoRepeat())
                button->click();
            return true;
        }
    }

    if (event->type() == QEvent::Resize && m_playlistView
        && obj == m_playlistView->viewport() && m_detailsToggleButton)
        updateLibraryLayout();

    // Navigation belongs to the focused library control. The window-wide
    // playback shortcuts remain active when focus returns to the player.
    if ((event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress)
        && m_leftPanel && obj == QApplication::focusWidget()
        && m_leftPanel->isAncestorOf(QApplication::focusWidget()))
    {
        auto* key = static_cast<QKeyEvent*>(event);
        const int k = key->key();
        const bool enter = k == Qt::Key_Return || k == Qt::Key_Enter;
        const bool list = obj == m_playlistView || obj == m_bookmarkList;
        const bool search = obj == m_searchEdit;
        auto* button = qobject_cast<QPushButton*>(obj);
        const bool arrow = k == Qt::Key_Up || k == Qt::Key_Down
            || (obj == m_playlistView && m_playlistGridMode
                && (k == Qt::Key_Left || k == Qt::Key_Right));
        const bool escape = k == Qt::Key_Escape && (search || list);
        const bool removeMark = obj == m_bookmarkList && k == Qt::Key_Delete;
        const bool activate = enter && (search || list || button);
        if ((key->modifiers() == Qt::NoModifier || key->modifiers() == Qt::KeypadModifier)
            && (escape || removeMark || activate || (list && arrow) || (button && k == Qt::Key_Space)))
        {
            if (event->type() == QEvent::ShortcutOverride)
            {
                event->accept();
                return true;
            }
            if (escape)
                setFocus(Qt::ShortcutFocusReason);
            else if (removeMark)
                onRemoveBookmark();
            else if (activate && button)
                button->click();
            else if (activate && search)
            {
                if (m_playlistModel->rowCount() > 0)
                {
                    m_playlistView->setCurrentIndex(m_playlistModel->index(0));
                    m_playlistView->setFocus(Qt::ShortcutFocusReason);
                }
            }
            else if (activate && obj == m_playlistView)
                playItemAtRow(currentPlaylistRow());
            else if (activate && obj == m_bookmarkList)
                onBookmarkActivated(m_bookmarkList->currentItem());
            else
                return false; // Native arrow navigation and button Space.
            return true;
        }
    }

    // Returning from Alt+Tab must restore a neutral focus target. If search
    // had focus, Left/Right would edit its caret instead of firing the
    // window-scoped video navigation shortcuts.
    if (obj == this && event->type() == QEvent::WindowActivate && m_searchEdit->hasFocus())
    {
        QTimer::singleShot(0, this, [this]() {
            if (isActiveWindow() && m_searchEdit && m_searchEdit->hasFocus())
                setFocus(Qt::ActiveWindowFocusReason);
        });
    }

    // Fullscreen OSD auto-show/hide: any mouse movement reveals BOTH the
    // bottom controls overlay and the top title overlay; the single-shot
    // m_fsHideTimer hides them together after a short idle period.
    if (isFullScreen() && (event->type() == QEvent::MouseMove
        || (event->type() == QEvent::KeyPress && obj == this
            && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Tab)))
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
        if (m_fsTitleLabel && !m_playbackTitle.isEmpty() && !m_fsTitleLabel->isVisible())
        {
            positionFsTitle();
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
            QScrollBar* sb = m_playlistView->verticalScrollBar();
            if (we->phase() == Qt::ScrollBegin)
                m_playlistWheelRemainder = 0.0;
            if (!we->pixelDelta().isNull())
            {
                sb->setValue(sb->value() - we->pixelDelta().y());
            }
            else
            {
                // Precision wheels send partial 120-unit steps. Accumulate
                // fractional pixels instead of dropping the small events.
                m_playlistWheelRemainder += we->angleDelta().y() / 120.0
                    * QApplication::wheelScrollLines() * sb->singleStep();
                const int pixels = qRound(m_playlistWheelRemainder);
                m_playlistWheelRemainder -= pixels;
                sb->setValue(sb->value() - pixels);
            }
            we->accept();
            return true;
        }
    }

    // Copy local URLs only. Directory traversal and thumbnail probes belong
    // to the worker, never to the event handler or a borrowed QMimeData.
    if ((event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove
         || event->type() == QEvent::Drop)
        && (obj == m_playlistView || obj == m_mpvWidget
            || (m_playlistView && obj == m_playlistView->viewport())))
    {
        auto* drop = static_cast<QDropEvent*>(event);
        if (m_importJob || !drop->mimeData()->hasUrls())
        {
            drop->ignore();
            return true;
        }
        drop->acceptProposedAction();
        if (event->type() == QEvent::Drop)
        {
            QStringList inputs;
            for (const QUrl& url : drop->mimeData()->urls())
                if (url.isLocalFile())
                    inputs.append(url.toLocalFile());
            startImport(inputs, obj == m_mpvWidget ? MediaImportJob::Source::PlayerDrop
                                                   : MediaImportJob::Source::PlaylistDrop);
        }
        return true;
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
    const QString path = m_playingItem ? m_playingItem->sheetPath : QString();

    if (path == m_seekPreviewSheetPath)
        return;   // already cached (or already-empty)

    m_seekPreviewSheetPath = path;
    m_sheetTimes.clear();
    if (path.isEmpty())
        m_seekPreviewSheet = QPixmap();
    else
    {
        const auto timing = SheetTiming::read(path, m_playingItem->filePath);
        m_sheetTimes = timing.seconds;
        m_seekPreviewSheet = timing.invalid ? QPixmap() : QPixmap(path);
    }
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
            if (!m_sheetTimes.isEmpty())
            {
                const auto nearest = std::min_element(m_sheetTimes.cbegin(), m_sheetTimes.cend(),
                    [tSec](double a, double b) { return std::abs(tSec - a) < std::abs(tSec - b); });
                idx = int(nearest - m_sheetTimes.cbegin());
            }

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
    updateSaveState();
    statusBar()->showMessage("평점과 메모를 자동 저장했습니다", 2500);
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
    // The modelReset handler restores selection and refreshes the inspector.
    m_playlistModel->loadFromDatabase(m_db);
    // A reimport can attach a new sheet even to a filtered-out playing row.
    // Refresh just the image fields, leaving any pending memo/rating edits intact.
    QSet<int> refreshed;
    for (const auto* slot : {&m_currentItem, &m_loadingItem, &m_playingItem})
    {
        if (!*slot || refreshed.contains((*slot)->id))
            continue;
        refreshed.insert((*slot)->id);
        if (const auto latest = m_db.getMediaById((*slot)->id))
            syncThumbnailFields(*latest, false);
    }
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
        resetLibraryFilters();

        const QString indexSheet = MediaImportJob::findIndexSheetFor(abs);
        (void)m_db.addMediaFileToFront(abs, indexSheet);
        if (const auto item = m_db.getMediaByPath(abs))
        {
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
    refreshLibraryUi();
    requestPlayback(abs, std::nullopt);
}

int MainWindow::currentPlaylistRow() const
{
    const QModelIndex idx = m_playlistView->currentIndex();
    return idx.isValid() ? idx.row() : -1;
}

int MainWindow::adjacentPlaylistRow(bool forward) const
{
    const auto& anchor = m_loadingItem ? m_loadingItem : m_playingItem;
    if (anchor)
        return m_playlistModel->adjacentRow(anchor->id, forward);
    const int row = currentPlaylistRow() + (forward ? 1 : -1);
    return row >= 0 && row < m_playlistModel->rowCount() ? row : -1;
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
    const int h = m_controlsBar->height();
    m_controlsBar->setGeometry(0, height() - h - 20, width(), h);
}

// Top-center OSD title, mirroring positionFsControlsBar(). The label sizes to
// its text (sizeHint) and is clamped so a very long title can't overflow the
// window width.
void MainWindow::positionFsTitle()
{
    if (!m_fsTitleLabel) return;
    m_fsTitleLabel->setText(m_fsTitleLabel->fontMetrics().elidedText(
        m_playbackTitle, Qt::ElideMiddle, qMax(1, width() - 80)));
    QSize sh = m_fsTitleLabel->sizeHint();
    int w = qMin(sh.width(), width() - 40);
    int x = (width() - w) / 2;
    m_fsTitleLabel->setGeometry(x, 20, w, sh.height());
}

void MainWindow::updateFsTitle()
{
    if (!m_fsTitleLabel) return;

    QString text;
    if (!m_playbackPath.isEmpty() && m_mpvWidget->hasFile())
    {
        text = m_playingItem && !m_playingItem->title.isEmpty()
             ? m_playingItem->title : QFileInfo(m_playbackPath).fileName();
        if (m_showVideoInfo->isChecked())
        {
            QStringList info;
            const int w = m_mpvWidget->videoWidth();
            const int h = m_mpvWidget->videoHeight();
            const auto codec = m_mpvWidget->videoCodec();
            const double fps = m_mpvWidget->videoFps();
            if (w > 0 && h > 0)
                info << QStringLiteral("%1×%2").arg(w).arg(h);
            if (!codec.isEmpty())
                info << codec;
            if (std::isfinite(fps) && fps > 0)
                info << QStringLiteral("%1 FPS").arg(fps, 0, 'g', 5);
            if (!info.isEmpty())
                text += QStringLiteral("   ·   ") + info.join(QStringLiteral("  ·  "));
        }
    }
    setWindowTitle(text.isEmpty() ? QStringLiteral("VideoPlayer")
                                  : text + QStringLiteral(" — VideoPlayer"));
    m_playbackTitle = text;
    if (text.isEmpty())
        m_fsTitleLabel->hide();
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
    if (m_importJob)
    {
        m_closeAfterImport = true;
        m_importJob->requestInterruption();
        statusBar()->showMessage("등록을 중단한 후 종료합니다…");
        e->ignore();
        return;
    }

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
    cancelAutoThumbnailJob();
    QMainWindow::closeEvent(e);
}
