#pragma once

#include <QByteArray>
#include <QString>
#include <QThread>

// A sheet is tied to the selected file at request time, never to the live
// playback decoder. Read jpeg() only after finished() / wait().
class IndexSheetGenerator final : public QThread
{
public:
    explicit IndexSheetGenerator(const QString& path, QObject* parent = nullptr)
        : QThread(parent), m_path(path) {}
    ~IndexSheetGenerator() override;
    const QByteArray& jpeg() const { return m_jpeg; }

private:
    void run() override;
    const QString m_path;
    QByteArray m_jpeg;
};
