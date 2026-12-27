#include "MainWindow.h"
#include "MpvPlayerWidget.h"
#include "PlaybackPipe.h"

#include <QDeadlineTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMenu>
#include <QMenuBar>
#include <QMutex>
#include <QDateTime>
#include <QPushButton>
#include <QSettings>
#include <QSlider>
#include <QStatusBar>
#include <QThreadPool>
#include <QTimer>
#include <QUuid>
#include <atomic>
#include <cmath>
extern "C" {
#include <mpv/client.h>
}

namespace {
// Probe only on explicit opt-in, one file at a time, outside the playback
// decoder. This state contains no window pointers and may outlive a request.
struct DurationCache {
    struct Entry { qint64 size; QDateTime modified; double seconds; };
    QMutex lock;
    QHash<QString, Entry> values;
};

struct QueueEstimate {
    std::atomic_bool cancelled{false};
    std::atomic<double> seconds{-1};
    std::atomic_bool done{false};
};

double probeDuration(const QString& path, const QueueEstimate& state)
{
    if (!QFileInfo(path).isFile() || state.cancelled)
        return -1;
    std::unique_ptr<mpv_handle, decltype(&mpv_terminate_destroy)> player(
        mpv_create(), mpv_terminate_destroy);
    auto* p = player.get();
    if (!p)
        return -1;
    for (const auto& [key, value] : {
             std::pair{"config", "no"}, {"vo", "null"}, {"audio", "no"},
             {"sid", "no"}, {"pause", "yes"}, {"hwdec", "no"},
             {"vd-lavc-threads", "1"}, {"sub-auto", "no"}, {"audio-file-auto", "no"}})
        if (mpv_set_option_string(p, key, value) < 0)
            return -1;
    if (mpv_initialize(p) < 0)
        return -1;
    const auto file = path.toUtf8();
    const char* args[]{"loadfile", file.constData(), nullptr};
    if (mpv_command_async(p, 0, args) < 0)
        return -1;
    QDeadlineTimer limit(5000);
    while (!state.cancelled && !limit.hasExpired())
    {
        const auto* event = mpv_wait_event(p, .05);
        if (event->event_id == MPV_EVENT_FILE_LOADED)
        {
            double duration = 0;
            if (mpv_get_property(p, "duration", MPV_FORMAT_DOUBLE, &duration) >= 0
                && duration > 0 && std::isfinite(duration))
                return duration;
            break;
        }
        if (event->event_id == MPV_EVENT_END_FILE || event->event_id == MPV_EVENT_SHUTDOWN
            || (event->event_id == MPV_EVENT_COMMAND_REPLY && event->error < 0))
            break;
    }
    return -1;
}
}

class PlaybackLinks final : public QObject
{
    MainWindow& window;
    QLocalServer server;
    QAction *overlay, *relay, *queue;
    QString token;
    QTimer fadeTimeout, estimateTimeout;
    std::shared_ptr<QueueEstimate> estimate;
    const std::shared_ptr<DurationCache> durations = std::make_shared<DurationCache>();
    bool fading = false;
    bool resumeEnabled = false;

    QAction* option(QMenu* menu, const QString& title, const QString& key)
    {
        auto* action = menu->addAction(title);
        action->setCheckable(true);
        action->setChecked(QSettings().value(key, false).toBool());
        connect(action, &QAction::toggled, this, [this, key](bool on) {
            QSettings().setValue(key, on);
            configure();
        });
        return action;
    }
    void configure()
    {
        resetEstimate();
        queue->setEnabled(overlay->isChecked());
        if (!overlay->isChecked())
            restoreVolume();
        if (!overlay->isChecked() && !relay->isChecked())
        {
            server.close();
            token.clear();
        }
        else if (!server.isListening() && !server.listen(playbackPipeName()))
            window.statusBar()->showMessage(tr("재생 연동을 시작하지 못했습니다. 다른 플레이어 창을 확인하세요."), 7000);
    }
    void restoreVolume()
    {
        if (!fading) return;
        fading = false;
        fadeTimeout.stop();
        window.m_mpvWidget->setVolume(window.m_volumeSlider->value());
    }
    void resetEstimate()
    {
        if (estimate)
            estimate->cancelled = true;
        estimate.reset();
    }
    void estimateQueue(QJsonObject& result, double remaining, double speed)
    {
        estimateTimeout.start();
        if (resumeEnabled != window.m_resumeEnabled)
            resetEstimate();
        if (!estimate)
        {
            resumeEnabled = window.m_resumeEnabled;
            estimate = std::make_shared<QueueEstimate>();
            auto* model = window.m_playlistModel;
            QList<QPair<QString, double>> files;
            for (int row = window.adjacentPlaylistRow(true); row >= 0 && row < model->rowCount(); ++row)
                if (const auto item = model->itemAt(row))
                    files.emplaceBack(item->filePath, resumeEnabled && item->resumePos >= 5 ? item->resumePos : 0.);
            QThreadPool::globalInstance()->start([files = std::move(files), job = estimate, cache = durations] {
                double total = 0;
                for (const auto& [path, resume] : files)
                {
                    if (job->cancelled) return;
                    QFileInfo info(path);
                    const auto modified = info.lastModified();
                    const auto size = info.size();
                    double duration = -1;
                    {
                        QMutexLocker guard(&cache->lock);
                        auto it = cache->values.constFind(path);
                        if (it != cache->values.cend() && modified.isValid()
                            && it->modified == modified && it->size == size)
                            duration = it->seconds;
                    }
                    if (duration < 0)
                    {
                        duration = probeDuration(path, *job);
                        if (duration > 0)
                        {
                            QMutexLocker guard(&cache->lock);
                            if (cache->values.size() >= 20000) cache->values.clear();
                            cache->values.insert(path, DurationCache::Entry{size, modified, duration});
                        }
                    }
                    if (duration <= 0) { total = -1; break; }
                    total += std::max(0., duration - resume);
                }
                job->seconds = total;
                job->done = true;
            });
        }
        if (!estimate->done)
            result["calculating"] = true;
        else if (estimate->seconds >= 0)
            result["queueSeconds"] = (remaining + estimate->seconds.load()) / speed;
        else
            result["queueUnknown"] = true;
    }

    QJsonObject answer(const QJsonObject& request)
    {
        QJsonObject result{{"v", 1}, {"playing", false}};
        const QString client = request.value("client").toString();
        const bool forOverlay = client == "overlay" && overlay->isChecked();
        if (request.value("v").toInt() != 1 || (!forOverlay && !(client == "relay" && relay->isChecked())))
            return result;
        auto* player = window.m_mpvWidget;
        if (!player->hasFile())
            return result;
        result["loaded"] = true;
        bool playing = !player->isPaused();
        if (playing && token.isEmpty())
            token = QUuid::createUuid().toString(QUuid::WithoutBraces);
        // Commands apply only to the very same uninterrupted playback.
        if (playing && request.value("token").toString() == token)
        {
            if (request.value("pause").toBool())
            {
                player->setPaused(true);
                token.clear();
                playing = false;
            }
            else if (forOverlay)
            {
                const double factor = request.value("fade").toDouble(1.);
                if (factor >= 0 && factor < 1)
                {
                    fading = true;
                    fadeTimeout.start();
                    player->setVolume(qRound(window.m_volumeSlider->value() * factor));
                }
                else
                    restoreVolume();
            }
        }
        result["playing"] = playing;
        if (playing)
            result["token"] = token;
        if (!forOverlay)
            return result;
        const double duration = player->duration();
        const double position = std::max(0., player->position());
        const double speed = player->speed();
        const bool loop = window.m_repeatMode != MainWindow::RepeatMode::None
                       || (window.m_pointA && window.m_pointB);
        result["position"] = position;
        result["duration"] = duration;
        result["speed"] = speed;
        result["repeat"] = loop;
        if (queue->isChecked() && window.m_playingItem && !loop
            && !window.m_shuffleAction->isChecked() && duration > 0 && speed > 0)
            estimateQueue(result, std::max(0., duration - position), speed);
        return result;
    }
    void accept()
    {
        while (auto* socket = server.nextPendingConnection())
        {
            socket->setReadBufferSize(1025);
            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            QTimer::singleShot(1500, socket, &QLocalSocket::abort);
            auto receive = [this, socket] {
                if (socket->state() != QLocalSocket::ConnectedState) return;
                if (socket->bytesAvailable() > 1024) { socket->abort(); return; }
                if (!socket->canReadLine()) return;
                const auto request = QJsonDocument::fromJson(socket->readLine()).object();
                const auto reply = QJsonDocument(answer(request)).toJson(QJsonDocument::Compact);
                socket->write(reply + '\n');
                socket->disconnectFromServer();
            };
            connect(socket, &QLocalSocket::readyRead, this, receive);
            receive();
        }
    }
public:
    explicit PlaybackLinks(MainWindow& parent) : QObject(&parent), window(parent)
    {
        auto* menu = window.m_moreButton->menu()->addMenu(tr("외부 앱 연동"));
        if (auto* tools = window.menuBar()->findChild<QMenu*>("ToolsMenu"))
            tools->addMenu(menu);
        overlay = option(menu, tr("WinOverlay 재생 정보와 취침 타이머"), "links/overlay");
        queue = option(menu, tr("목록 남은 시간 계산 (다음 영상 길이 읽기)"), "links/queue");
        relay = option(menu, tr("Media Focus Relay 재생 제어"), "links/relay");
        fadeTimeout.setSingleShot(true);
        fadeTimeout.setInterval(2600);
        connect(&fadeTimeout, &QTimer::timeout, this, &PlaybackLinks::restoreVolume);
        estimateTimeout.setSingleShot(true);
        estimateTimeout.setInterval(5000);
        connect(&estimateTimeout, &QTimer::timeout, this, &PlaybackLinks::resetEstimate);
        connect(window.m_shuffleAction, &QAction::toggled, this, &PlaybackLinks::resetEstimate);
        connect(window.m_playlistModel, &QAbstractItemModel::modelReset, this, &PlaybackLinks::resetEstimate);
        connect(window.m_mpvWidget, &MpvPlayerWidget::fileLoaded, this, [this] {
            token.clear(); restoreVolume(); resetEstimate();
        });
        connect(window.m_mpvWidget, &MpvPlayerWidget::pauseStateChanged, this, [this](bool paused) {
            token.clear();
            if (paused) restoreVolume();
        });
        server.setSocketOptions(QLocalServer::UserAccessOption);
        connect(&server, &QLocalServer::newConnection, this, &PlaybackLinks::accept);
        configure();
    }
    ~PlaybackLinks() override { resetEstimate(); }
};

void MainWindow::setupPlaybackLinks()
{
#ifdef Q_OS_WIN
    new PlaybackLinks(*this);
#endif
}
