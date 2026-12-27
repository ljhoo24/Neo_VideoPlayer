#pragma once

#include <QLocalServer>
#include <QLockFile>

class MainWindow;

// Hold the per-user lock for the entire lifetime of the listening socket.
// Connections made during startup wait in the server queue until attach().
class SingleInstance final
{
public:
    enum class Result { Primary, Forwarded, Failed };

    explicit SingleInstance(const QString& dataDir);
    Result start(const QString& path);
    void attach(MainWindow& window);

private:
    QLockFile m_lock;
    const QString m_name;
    QLocalServer m_server;
};
