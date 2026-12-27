#pragma once

#include <QWidget>

// Forward-declare the opaque mpv C types to avoid polluting headers
struct mpv_handle;
struct mpv_event;
class QWheelEvent;
class QMouseEvent;

// ============================================================
// MpvPlayerWidget
//   Embeds libmpv into a native Qt widget via the WID option.
//   All mpv event processing is marshalled to the Qt main thread
//   via the wakeup-callback + QMetaObject::invokeMethod pattern.
// ============================================================
class MpvPlayerWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit MpvPlayerWidget(QWidget* parent = nullptr);
    ~MpvPlayerWidget() override;

    // Non-copyable
    MpvPlayerWidget(const MpvPlayerWidget&)            = delete;
    MpvPlayerWidget& operator=(const MpvPlayerWidget&) = delete;

    // ---- Playback control ----
    [[nodiscard]] bool loadFile(const QString& filePath);
    void stop();
    void seek(double seconds);
    void seekRelative(double seconds);    // + forward / - backward
    void setVolume(int volume);     // 0-100
    void setPaused(bool paused);

    // ---- Playback speed ----
    // 0.5 .. 2.0 typically; 1.0 = normal. Maps directly to mpv's "speed"
    // property. setSpeed is a no-op-safe wrapper; speed() reads back the
    // last value we cached (mpv keeps "speed" globally across files).
    void   setSpeed(double speed);
    [[nodiscard]] double speed() const noexcept { return m_speed; }

    // ---- Frame stepping ----
    // mpv's frame-step / frame-back-step advance exactly one frame and
    // leave playback paused — the canonical way to inspect a clip frame
    // by frame.
    void frameStep();
    void frameBackStep();

    // ---- Feature toggles ----
    //
    // UpscaleMode — three-step rendering profile that the UI cycles
    // through. The integer values are baked into QSettings, so do NOT
    // renumber existing entries (only append new ones at the end).
    //   Off       0 → bilinear everywhere, no post-processing (fast)
    //   Standard  1 → ewa_lanczossharp + sigmoid + deband + light
    //                 ffmpeg `unsharp` pass (works on any GPU)
    //   NvidiaNis 2 → NVIDIA Image Scaling GLSL compute shader loaded
    //                 via mpv's glsl-shaders. NIS does its own scaling
    //                 + adaptive sharpening, so we drop both
    //                 ewa_lanczossharp and the unsharp vf in this mode.
    enum class UpscaleMode : int
    {
        Off       = 0,
        Standard  = 1,
        NvidiaNis = 2,
    };

    void setUpscaleMode(UpscaleMode mode);
    [[nodiscard]] UpscaleMode upscaleMode() const noexcept { return m_upscaleMode; }

    // NIS sharpening strength (0.0 .. 1.0, default 0.5 — the NIS
    // shader's neutral midpoint). The value is baked into a runtime
    // copy of the shader (the `#define SHARPNESS X.XX` line on top) and
    // mpv is asked to reload it. Has no visible effect unless the
    // current mode is NvidiaNis. Setter triggers an immediate re-apply
    // when in NIS mode; in other modes the value is just stored for
    // later.
    void setNisSharpness(double sharpness);
    [[nodiscard]] double nisSharpness() const noexcept { return m_nisSharpness; }

    // ---- Video adjustments ----
    // These map to standalone mpv runtime properties and are entirely
    // independent of the upscale vf chain (applyUpscalingProfile),
    // so the two features never clobber each other.
    //
    //   setAspectOverride — an empty QString disables the override and
    //     uses the container aspect. Explicit ratios are passed directly
    //     to "video-aspect-override", e.g. "16:9", "4:3", "1.85:1", "2.35:1".
    //   setRotate          — "video-rotate" in degrees. mpv normalises to
    //     0..359; we feed 0/90/180/270. rotateStep() cycles +90.
    //   setZoom            — "video-zoom", a log2 scale (0 = 100%, 1 = 200%,
    //     -1 = 50%). zoomIn/zoomOut nudge by a fixed step.
    //   setPan             — "video-pan-x" / "video-pan-y", each -1..1.
    //   setDeinterlace     — "deinterlace" ("yes"/"no").
    //   resetVideoAdjustments — back to defaults (auto/0/100%/centre/off).
    void setAspectOverride(const QString& ratio);
    void setRotate(int degrees);
    void rotateStep();                 // cycle +90° (wraps 270 -> 0)
    void setZoom(double zoom);
    void zoomIn();                     // +1 step
    void zoomOut();                    // -1 step
    void setPan(double x, double y);
    void setDeinterlace(bool on);
    void resetVideoAdjustments();

    [[nodiscard]] int    rotate()      const noexcept { return m_rotate; }
    [[nodiscard]] double zoom()        const noexcept { return m_zoom; }
    [[nodiscard]] bool   deinterlace() const noexcept { return m_deinterlace; }

    // ---- Audio processing ----
    // Loudness normalization + a simple bass/treble/preamp boost, all
    // realised through mpv's global "af" (audio-filter) property. The
    // pieces are composed into one ffmpeg-style filter chain by
    // rebuildAudioChain(); each setter updates the cached state and
    // rebuilds. Gains are in dB, clamped to -12..+12 (0 = flat/no-op,
    // so a 0 piece is simply omitted from the chain). resetAudio()
    // restores every audio knob to its default and clears the chain.
    //
    // "af" is a GLOBAL mpv property (it persists across loadfile), so
    // applying on change is sufficient — no per-file re-apply needed.
    void setAudioNormalize(bool on);
    void setBassGain(int dB);     // -12..+12
    void setTrebleGain(int dB);   // -12..+12
    void setPreampGain(int dB);   // -12..+12  ("부스트")
    void resetAudio();

    [[nodiscard]] bool audioNormalize() const noexcept { return m_audioNormalize; }
    [[nodiscard]] int  bassGain()       const noexcept { return m_bassGain; }
    [[nodiscard]] int  trebleGain()     const noexcept { return m_trebleGain; }
    [[nodiscard]] int  preampGain()     const noexcept { return m_preampGain; }

    [[nodiscard]] bool takeScreenshot(const QString& outputPath);

    // ---- State queries ----
    [[nodiscard]] bool   isPaused()  const noexcept { return m_paused; }
    [[nodiscard]] double duration()  const noexcept { return m_duration; }
    [[nodiscard]] double position()  const noexcept { return m_position; }

    // True once the current request loaded and mpv has not gone idle.
    // Used to distinguish "togglePause should resume" from
    // "togglePause has nothing to act on, start playback instead" —
    // e.g. right after app startup when the selection was restored but
    // loadFile has not been called yet.
    [[nodiscard]] bool   hasFile()   const;
    [[nodiscard]] QString currentFilePath() const;

    // ---- Video info (queried live from mpv; valid only after a file is loaded) ----
    [[nodiscard]] int     videoWidth()  const;
    [[nodiscard]] int     videoHeight() const;
    [[nodiscard]] double  videoFps()    const;
    [[nodiscard]] QString videoCodec()  const;

public slots:
    void togglePause();

signals:
    void positionChanged(double seconds);
    void durationChanged(double seconds);
    void pauseStateChanged(bool paused);
    void fileLoaded(const QString& filePath);
    void fileEnded();
    void fileFailed(const QString& reason);
    void playbackRestarted();
    void videoInfoChanged();

    // ---- Mouse gestures over the video surface ----
    // mpv embeds its renderer in a WS_DISABLED child window, so Windows
    // routes mouse input to this parent widget; wheelEvent /
    // mouseDoubleClickEvent emit these. MainWindow owns the resulting
    // state (volume slider, fullscreen window mode) so the UI stays in
    // sync — the widget itself stays stateless.
    void wheelVolumeStep(int deltaSteps);   // positive = wheel up
    void doubleClicked();

protected:
    // mpv embeds its renderer in a WS_DISABLED child HWND, so Windows
    // routes mouse input over the video to THIS parent widget. We handle
    // the gestures here and emit signals; MainWindow owns the state.
    void wheelEvent(QWheelEvent* e) override;
    void mouseDoubleClickEvent(QMouseEvent* e) override;

private slots:
    // Dispatched from wakeupCallback via QMetaObject::invokeMethod
    void onMpvEvents();

private:
    mpv_handle* m_mpv{nullptr};
    // libmpv's FILE_LOADED does not carry an ID. Match it to START_FILE
    // and the entry created by our most recent loadfile (even on replay).
    qint64      m_requestedEntry{-1};
    qint64      m_startedEntry{-1};
    bool        m_loaded{false};
    bool        m_paused{true};
    double      m_duration{0.0};
    double      m_position{0.0};
    int         m_volumeWheelRemainder{0};
    UpscaleMode m_upscaleMode{UpscaleMode::Off};
    double      m_nisSharpness{0.5};   // 0.0..1.0, NIS shader SHARPNESS
    double      m_speed{1.0};           // playback speed (mpv "speed" property)

    // ---- Video adjustment state (accumulated by the +/- and rotate-step
    // helpers; mirrors the corresponding mpv properties) ----
    int         m_rotate{0};            // 0/90/180/270, "video-rotate"
    double      m_zoom{0.0};            // log2 zoom, "video-zoom"
    double      m_panX{0.0};            // "video-pan-x", -1..1
    double      m_panY{0.0};            // "video-pan-y", -1..1
    bool        m_deinterlace{false};   // "deinterlace"

    // ---- Audio processing state (composed into the "af" chain) ----
    bool        m_audioNormalize{false};   // dynaudnorm loudness normalize
    int         m_bassGain{0};             // dB, -12..+12 (0 = flat)
    int         m_trebleGain{0};           // dB, -12..+12 (0 = flat)
    int         m_preampGain{0};           // dB, -12..+12 (0 = flat) "부스트"

    bool        m_initialized{false};

    void observeProperties();
    void resetPlayback();
    void applyUpscalingProfile();
    // Compose the single "af" chain string from the enabled audio pieces
    // and push it to mpv. Empty chain → clears "af".
    void rebuildAudioChain();
    void registerMouseBindings();
    void handleMpvEvent(mpv_event* event);

    // Static C-style callback required by the mpv C API
    static void wakeupCallback(void* ctx);
};
