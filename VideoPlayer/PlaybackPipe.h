#pragma once
#include <QString>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

inline QString playbackPipeName()
{
    // Also restrict the listener to this user with QLocalServer::UserAccessOption.
    QString name = QStringLiteral("CustomMedia.VideoPlayer.v1");
#ifdef Q_OS_WIN
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    name += QLatin1Char('.') + QString::number(session);
#endif
    return name;
}
