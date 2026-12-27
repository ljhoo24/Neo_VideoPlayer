#pragma once

#include <QByteArray>
#include <QString>
#include <QThread>
#include <QList>

struct SheetTiming
{
    QList<double> seconds;
    bool estimated{false};
    bool invalid{false};
    static SheetTiming read(const QString& image, const QString& video);
};

// A sheet is tied to the selected file at request time, never to the live
// playback decoder. Read jpeg() only after finished() / wait().
class IndexSheetGenerator final : public QThread
{
public:
    explicit IndexSheetGenerator(const QString& path, QObject* parent = nullptr,
                                 bool reuse = false, const QString& existing = {})
        : QThread(parent), m_path(path), m_existing(existing), m_reuse(reuse) {}
    ~IndexSheetGenerator() override;
    const QByteArray& jpeg() const { return m_jpeg; }
    const QByteArray& metadata() const { return m_metadata; }
    const QString& reusedPath() const { return m_reusedPath; }

private:
    void run() override;
    const QString m_path;
    const QString m_existing;
    const bool m_reuse;
    QString m_reusedPath;
    QByteArray m_jpeg;
    QByteArray m_metadata;
};
