// Windows Chrome Native Messaging adapter. It has no file-open or launch path.
#include "PlaybackPipe.h"
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QThread>
#include <QElapsedTimer>
#include <QUuid>
#include <cstring>

namespace {
bool writeFrame(HANDLE out, const QByteArray& message)
{
    const auto size = static_cast<DWORD>(message.size());
    DWORD written = 0;
    return WriteFile(out, &size, sizeof(size), &written, nullptr) && written == sizeof(size)
        && WriteFile(out, message.constData(), size, &written, nullptr) && written == size;
}

// No browser URLs, IDs, or user-supplied commands pass through this boundary.
QByteArray poll(const QString& pauseToken)
{
    QJsonObject request{{"v", 1}, {"client", "relay"}};
    if (!pauseToken.isEmpty())
    {
        request["pause"] = true;
        request["token"] = pauseToken;
    }
    QJsonObject status{{"v", 1}, {"playing", false}};
    QLocalSocket socket;
    socket.setReadBufferSize(1024);
    socket.connectToServer(playbackPipeName());
    if (socket.waitForConnected(160))
    {
        socket.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
        socket.flush();
        QElapsedTimer wait;
        wait.start();
        while (!socket.canReadLine() && wait.elapsed() < 450 && socket.waitForReadyRead(100)) {}
        // Do not interpret a stalled UI thread as the end of playback.
        if (!socket.canReadLine()) return {};
        {
            const auto response = QJsonDocument::fromJson(socket.readLine()).object();
            if (response.value("v").toInt() != 1) return {};
            status["loaded"] = response.value("loaded").toBool();
            const auto token = response.value("token").toString();
            if (response.value("playing").toBool() && !QUuid(token).isNull())
            {
                status["playing"] = true;
                status["token"] = token;
            }
        }
    }
    else if (socket.error() != QLocalSocket::ServerNotFoundError)
        return {};
    return QJsonDocument(status).toJson(QJsonDocument::Compact);
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    if (!app.arguments().value(1).startsWith("chrome-extension://"))
        return 1;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    QByteArray pending, last;
    QString pauseToken;
    QElapsedTimer timer;
    timer.start();
    for (;;)
    {
        DWORD available = 0;
        if (!PeekNamedPipe(in, nullptr, 0, nullptr, &available, nullptr))
            return 0;
        if (available)
        {
            char buffer[1024];
            DWORD count = 0;
            if (!ReadFile(in, buffer, qMin<DWORD>(sizeof(buffer), available), &count, nullptr) || !count)
                return 0;
            pending.append(buffer, count);
            while (pending.size() >= 4)
            {
                DWORD length = 0;
                std::memcpy(&length, pending.constData(), 4);
                if (!length || length > 1024) return 1;
                if (pending.size() < length + 4) break;
                const auto msg = QJsonDocument::fromJson(pending.mid(4, length)).object();
                pending.remove(0, length + 4);
                if (msg.value("v").toInt() == 1 && msg.value("pause").toBool()
                    && !QUuid(msg.value("token").toString()).isNull())
                    pauseToken = msg.value("token").toString();
            }
        }
        if (last.isEmpty() || timer.elapsed() >= 500 || !pauseToken.isEmpty())
        {
            const auto result = poll(pauseToken);
            if (!result.isEmpty())
            {
                if ((result != last || !pauseToken.isEmpty()) && !writeFrame(out, result))
                    return 0;
                last = result;
                pauseToken.clear();
            }
            timer.restart();
        }
        QThread::msleep(100);
    }
}
