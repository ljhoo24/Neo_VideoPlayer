#include "IndexSheetGenerator.h"
#include "MediaImportJob.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDeadlineTimer>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QFontMetrics>
#include <QImageReader>
#include <QPainter>
#include <QTemporaryDir>
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <utility>
extern "C" {
#include <mpv/client.h>
}

namespace
{
constexpr int TARGET_WIDTH = 1920;
constexpr int COLS = 4;
constexpr int ROWS = 3;
constexpr int FRAME_COUNT = COLS * ROWS;
constexpr int HEADER_H = 96;

class Sheet
{
public:
    explicit Sheet(const QString& path) : m_videoPath(path) {}

    QByteArray generate(QByteArray& metadata)
    {
        const QFileInfo original(m_videoPath);
        const auto modified = original.lastModified();
        using Player = std::unique_ptr<mpv_handle, decltype(&mpv_terminate_destroy)>;
        Player player(mpv_create(), mpv_terminate_destroy);
        if (!player)
            return {};
        auto* mpv = player.get();
        // A paused, CPU-only decoder with no window, audio device or OSD.
        // Seeking it cannot interrupt playback or modify resume/loop state.
        for (const auto& [key, value] : {
                std::pair{"vo", "null"}, {"audio", "no"}, {"sid", "no"},
                {"pause", "yes"}, {"keep-open", "yes"}, {"hwdec", "no"},
                {"vd-lavc-threads", "2"}, {"osd-level", "0"}, {"config", "no"}})
        {
            if (mpv_set_option_string(mpv, key, value) < 0)
            {
                qWarning() << "[Sheet] unsupported decoder option" << key;
                return {};
            }
        }
        if (mpv_initialize(mpv) < 0)
            return {};
        const QByteArray path = QDir::toNativeSeparators(m_videoPath).toUtf8();
        const char* load[] = {"loadfile", path.constData(), nullptr};
        if (mpv_command(mpv, load) < 0 || !waitForFrame(mpv))
            return {};

        int64_t w = 0, h = 0;
        if (mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &m_duration) < 0
            || !std::isfinite(m_duration) || m_duration <= 0 || m_duration > 2147483647
            || mpv_get_property(mpv, "width", MPV_FORMAT_INT64, &w) < 0
            || mpv_get_property(mpv, "height", MPV_FORMAT_INT64, &h) < 0
            || w <= 0 || h <= 0)
            return {};
        m_videoW = static_cast<int>(w);
        m_videoH = static_cast<int>(h);
        m_fileSize = QFileInfo(m_videoPath).size();
        for (const char* key : {"current-tracks/video/codec", "video-format",
                                "current-tracks/video/codec-desc", "video-codec"})
        {
            char* raw = mpv_get_property_string(mpv, key);
            if (!raw)
                continue;
            const QString codec = QString::fromUtf8(raw).trimmed();
            mpv_free(raw);
            if (!codec.isEmpty() && codec.compare("unknown", Qt::CaseInsensitive) != 0
                                 && codec.compare("N/A", Qt::CaseInsensitive) != 0)
            {
                m_codec = codec;
                break;
            }
        }

        QTemporaryDir dir;
        if (!dir.isValid())
            return {};
        const QString file = dir.filePath("frame.jpg");
        const QByteArray frame = QDir::toNativeSeparators(file).toUtf8();
        const char* shot[] = {"screenshot-to-file", frame.constData(), "video", nullptr};
        const int width = TARGET_WIDTH / COLS;
        const int height = std::clamp(int(double(width) * m_videoH / m_videoW), 1, 1920);
        for (int i = 0; i < FRAME_COUNT; ++i)
        {
            m_timestamps[i] = m_duration * (0.05 + 0.90 * i / (FRAME_COUNT - 1));
            const QByteArray position = QByteArray::number(m_timestamps[i], 'f', 6);
            const char* seek[] = {"seek", position.constData(), "absolute+exact", nullptr};
            if (interrupted() || mpv_command(mpv, seek) < 0 || !waitForFrame(mpv)
                || mpv_command(mpv, shot) < 0)
            {
                qWarning() << "[Sheet] capture failed at frame" << i;
                return {};
            }
            // Retain only the scaled cells, even with 4K/8K source videos.
            double actual{};
            if (mpv_get_property(mpv, "time-pos", MPV_FORMAT_DOUBLE, &actual) < 0
                || !std::isfinite(actual) || actual < 0.0)
                return {};
            m_timestamps[i] = actual;
            QImageReader reader(file);
            reader.setScaledSize(QSize(width, height));
            m_frames[i] = reader.read();
            if (m_frames[i].isNull())
                return {};
        }
        const QFileInfo current(m_videoPath);
        if (interrupted() || current.size() != m_fileSize || current.lastModified() != modified)
            return {};
        const QByteArray jpeg = compose();
        QJsonArray times;
        for (double pos : m_timestamps)
            times.append(qRound64(pos * 1000));
        metadata = QJsonDocument(QJsonObject{
            {"version", 1}, {"columns", COLS}, {"rows", ROWS}, {"header", HEADER_H},
            {"source_name", original.fileName()}, {"source_bytes", m_fileSize},
            {"timestamps_ms", times}, {"estimated", false},
            {"image_sha256", QString::fromLatin1(QCryptographicHash::hash(
                 jpeg, QCryptographicHash::Sha256).toHex())}
        }).toJson(QJsonDocument::Compact);
        return jpeg;
    }

private:
    static bool interrupted() { return QThread::currentThread()->isInterruptionRequested(); }

    static bool waitForFrame(mpv_handle* mpv)
    {
        QDeadlineTimer deadline(15000);
        while (!deadline.hasExpired() && !interrupted())
        {
            const auto* event = mpv_wait_event(mpv, 0.05);
            if (event->event_id == MPV_EVENT_PLAYBACK_RESTART)
                return true;
            if (event->event_id == MPV_EVENT_END_FILE || event->event_id == MPV_EVENT_SHUTDOWN)
                return false;
        }
        return false;
    }

    QByteArray compose() const
    {
        const int cell_w   = TARGET_WIDTH / COLS;
        const int cell_h   = m_frames.front().height();
        const int canvas_h = HEADER_H + ROWS * cell_h;

        QImage canvas(TARGET_WIDTH, canvas_h, QImage::Format_RGB32);
        if (canvas.isNull())
            return {};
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
        for (int i = 0; i < FRAME_COUNT; ++i)
        {
            const int col = i % COLS;
            const int row = i / COLS;
            const int x   = col * cell_w;
            const int y   = HEADER_H + row * cell_h;

            p.drawImage(x, y, m_frames[i]);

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

        QBuffer output;
        if (!output.open(QIODevice::WriteOnly) || !canvas.save(&output, "JPEG", 92))
            return {};
        return output.data();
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

    const QString m_videoPath;
    std::array<QImage, FRAME_COUNT> m_frames;
    std::array<double, FRAME_COUNT> m_timestamps{};
    int m_videoW{0}, m_videoH{0};
    double m_duration{0.0};
    QString m_codec;
    qint64 m_fileSize{0};
};
}

IndexSheetGenerator::~IndexSheetGenerator()
{
    requestInterruption();
    wait();
}

void IndexSheetGenerator::run()
{
    if (m_reuse)
    {
        const auto usable = [this](const QString& candidate) {
            return !candidate.isEmpty() && QImageReader(candidate).canRead()
                && !SheetTiming::read(candidate, m_path).invalid;
        };
        if (usable(m_existing))
            m_reusedPath = m_existing;
        else if (const auto path = MediaImportJob::findIndexSheetFor(m_path, this); usable(path))
            m_reusedPath = path;
        if (!m_reusedPath.isEmpty() || isInterruptionRequested())
            return;
    }
    m_jpeg = Sheet(m_path).generate(m_metadata);
}

SheetTiming SheetTiming::read(const QString& image, const QString& video)
{
    QFile json(image + ".json");
    if (!json.exists())
        return {}; // Legacy sheet. Its timestamps can only be approximated.
    SheetTiming result;
    result.invalid = true;
    if (!json.open(QIODevice::ReadOnly) || json.size() > 65536)
        return result;
    const auto data = QJsonDocument::fromJson(json.readAll()).object();
    const auto times = data["timestamps_ms"].toArray();
    if (data["version"].toInt() != 1 || data["columns"].toInt() != COLS
        || data["rows"].toInt() != ROWS || data["header"].toInt() != HEADER_H
        || data["source_bytes"].toInteger(-1) != QFileInfo(video).size()
        || times.isEmpty() || times.size() > FRAME_COUNT)
        return result;
    QFile jpeg(image);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!jpeg.open(QIODevice::ReadOnly) || jpeg.size() > 64 * 1024 * 1024
        || !hash.addData(&jpeg) || data["image_sha256"].toString().toLatin1() != hash.result().toHex())
        return result;
    QList<double> seconds;
    for (const auto& t : times)
    {
        const auto ms = t.toInteger(-1);
        if (ms < 0 || ms > 2147483647000LL)
            return result;
        seconds.append(ms / 1000.0);
    }
    result.seconds = seconds;
    result.estimated = data["estimated"].toBool();
    result.invalid = false;
    return result;
}
