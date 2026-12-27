#include "SingleInstance.h"
#include "MainWindow.h"

#include <QDir>
#include <QElapsedTimer>
#include <QLocalSocket>
#include <QThread>
#include <QTimer>
#include <QUuid>

namespace
{
constexpr qint64 maxPayload = 256 * 1024;
constexpr int timeoutMs = 10000;

void acceptRequest(QLocalSocket* socket, MainWindow& window)
{
    // A NUL terminator makes an empty request (activate only) unambiguous.
    socket->setReadBufferSize(maxPayload + 1);
    QObject::connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
    QTimer::singleShot(timeoutMs, socket, &QLocalSocket::abort);
    auto receive = [socket, &window] {
        if (socket->state() != QLocalSocket::ConnectedState)
            return;
        QByteArray payload = socket->peek(maxPayload + 1);
        const auto end = payload.indexOf('\0');
        if (end < 0 && payload.size() <= maxPayload)
            return;
        if (end < 0 || end != payload.size() - 1)
        {
            socket->abort();
            return;
        }
        socket->readAll();
        const QString path = QString::fromUtf8(payload.constData(), end);
        QTimer::singleShot(0, &window, [&window, path] {
            if (window.isMinimized())
                window.showNormal();
            window.show();
            window.raise();
            window.activateWindow();
            if (!path.isEmpty())
                window.openExternalFile(path);
        });
        socket->write("OK", 2);
        socket->disconnectFromServer();
    };
    QObject::connect(socket, &QLocalSocket::readyRead, &window, receive);
    receive();
}
}

SingleInstance::SingleInstance(const QString& dataDir)
    : m_lock(QDir(dataDir).filePath(QStringLiteral("instance.lock")))
    , m_name(QStringLiteral("CustomMedia.VideoPlayer.") +
             QUuid::createUuidV5(QUuid(), dataDir).toString(QUuid::WithoutBraces))
{
    // Long-running playback must never make a live owner's lock stale.
    m_lock.setStaleLockTime(0);
}

SingleInstance::Result SingleInstance::start(const QString& path)
{
    QByteArray request = path.toUtf8();
    if (request.size() > maxPayload)
        return Result::Failed;
    request.append('\0');

    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < timeoutMs)
    {
        if (m_lock.tryLock(0))
        {
            // Only the lock holder may remove a stale endpoint.
            QLocalServer::removeServer(m_name);
            m_server.setSocketOptions(QLocalServer::UserAccessOption);
            if (m_server.listen(m_name))
                return Result::Primary;
            qWarning() << "Cannot start local server:" << m_server.errorString();
            return Result::Failed;
        }
        if (m_lock.error() != QLockFile::LockFailedError)
            return Result::Failed;

        QLocalSocket peer;
        peer.connectToServer(m_name);
        if (!peer.waitForConnected(200))
        {
            // The owner may still be between tryLock() and listen().
            QThread::msleep(40);
            continue;
        }
        if (peer.write(request) != request.size())
            return Result::Failed;
        peer.flush();
        // Never resend a possibly delivered request after a missing reply.
        QByteArray reply;
        while (reply.size() < 2)
        {
            const int remaining = timeoutMs - int(elapsed.elapsed());
            if (!peer.bytesAvailable() &&
                (remaining <= 0 || !peer.waitForReadyRead(remaining)))
                return Result::Failed;
            reply += peer.readAll();
        }
        return reply == "OK" ? Result::Forwarded : Result::Failed;
    }
    return Result::Failed;
}

void SingleInstance::attach(MainWindow& window)
{
    auto drain = [this, &window] {
        while (auto* socket = m_server.nextPendingConnection())
            acceptRequest(socket, window);
    };
    QObject::connect(&m_server, &QLocalServer::newConnection, &window, drain);
    drain();
}
