#include "PeoplePlan.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QRegularExpression>
#include <QSet>

namespace
{
QString pathKey(QString raw)
{
    if (raw.isEmpty() || raw.contains(QChar::Null))
        return {};
    raw = QDir::fromNativeSeparators(raw);
    if (!QDir::isAbsolutePath(raw) || raw.startsWith(':'))
        return {};
    QString key = QDir::cleanPath(raw);
#ifdef Q_OS_WIN
    key = key.toCaseFolded();
#endif
    return key;
}

bool validLabel(const QString& name)
{
    static const QRegularExpression invalid(R"([<>:"/\\|*\x00-\x1f])");
    return !name.isEmpty() && name.size() <= 255 && !name.contains(invalid);
}

QString displayLabel(const QString& person, const QString& scope)
{
    // FaceSort numbers start over in unrelated plans. Named labels, such
    // as a manually reviewed name, can be reused across plans.
    static const QRegularExpression automatic("^Person_[0-9]+$", QRegularExpression::CaseInsensitiveOption);
    return automatic.match(person).hasMatch() ? person + " · " + scope : person;
}

bool matchesSignature(const MediaItem& item, const QJsonValue& signature)
{
    const QFileInfo file(item.filePath);
    if (!file.isFile())
        return false;
    if (signature.isUndefined()) // Earlier v2 plans had no 'files' map.
        return true;
    const auto values = signature.toArray();
    if (values.size() != 2 || values.at(0).toInteger(-1) != file.size() || !values.at(1).isDouble())
        return false;
    // Python stores ns, while QFileInfo exposes whole ms.
    return values.at(1).toInteger() / 1000000 == file.lastModified().toMSecsSinceEpoch();
}
}

PeoplePlan readPeoplePlan(const QString& path, const std::vector<MediaItem>& media,
                          bool onlyUnclassified, const QPromise<PeoplePlan>& job)
{
    PeoplePlan plan;
    QFile input(path);
    if (!input.open(QIODevice::ReadOnly))
    {
        plan.error = QObject::tr("분석 결과를 열 수 없습니다. 파일 위치를 확인해 주세요.");
        return plan;
    }
    // v2 may include large base64 crops. Bound the allocation and never
    // decode or persist these (or any embedded face vectors).
    constexpr qint64 limit = 256 * 1024 * 1024;
    if (input.size() > limit)
    {
        plan.error = QObject::tr("분석 결과가 256 MiB를 넘습니다. 작은 단위로 나누어 분석해 주세요.");
        return plan;
    }
    const auto root = QJsonDocument::fromJson(input.read(limit + 1)).object();
    if (root.value("version").toInt() != 2 || !root.value("units").isArray()
        || (root.contains("files") && !root.value("files").isObject()))
    {
        plan.error = QObject::tr("FaceSort v2 분석 결과가 필요합니다. plan.json 파일을 확인해 주세요.");
        return plan;
    }
    const QString source = root.value("id").toString();
    const QString scope = QString::fromLatin1(QCryptographicHash::hash(
        (source.isEmpty() ? pathKey(path) : source).toUtf8(), QCryptographicHash::Sha256)
        .toHex().left(10));
    QHash<QString, const MediaItem*> index;
    for (const auto& item : media)
    {
        const auto key = pathKey(item.filePath);
        if (!key.isEmpty())
            index.insert(key, index.contains(key) ? nullptr : &item);
    }

    const auto files = root.value("files").toObject();
    const auto renamed = root.value("renamed").toObject();
    QSet<int> seen;
    const auto addVideo = [&](const QJsonObject& video) {
        const auto raw = video.value("path").toString();
        const auto* item = index.value(pathKey(raw));
        const auto label = video.value("person").toString().trimmed();
        if (!item || (onlyUnclassified && !item->people.isEmpty()) || !validLabel(label)
            || (video.contains("others") && !video.value("others").isArray())
            || (root.contains("files") && !files.contains(raw))
            || !matchesSignature(*item, files.value(raw)))
        {
            ++plan.skipped;
            return;
        }
        if (seen.contains(item->id))
        {
            plan.error = QObject::tr("분석 결과에 같은 영상이 두 번 포함되어 적용을 중단했습니다.");
            return;
        }
        seen.insert(item->id);
        QStringList names;
        const auto addName = [&](const QString& name) {
            if (name == "_noface" || name == "_unsure" || name.endsWith('?'))
                return;
            const auto display = displayLabel(name, scope);
            if (!names.contains(display))
                names.append(display);
        };
        addName(label);
        for (const auto& other : video.value("others").toArray())
        {
            const QString name = other.toString().trimmed();
            if (!validLabel(name))
            {
                ++plan.skipped;
                return;
            }
            addName(name);
        }
        if (item->people == names)
            ++plan.unchanged;
        else
        {
            if (!item->people.isEmpty())
                ++plan.replaced;
            plan.changes.append(PeopleChange{item->id, item->filePath, names});
        }
    };
    for (const auto& value : root.value("units").toArray())
    {
        if (job.isCanceled() || !plan.error.isEmpty())
            break;
        const auto unit = value.toObject();
        if (unit.value("kind").toString() == "video")
            addVideo(unit);
        else if (unit.value("kind").toString() == "folder" && unit.value("videos").isArray())
        {
            // Folder votes are not co-stars. Each video has its own label.
            for (const auto& video : unit.value("videos").toArray())
            {
                if (job.isCanceled() || !plan.error.isEmpty())
                    break;
                auto assignment = video.toObject();
                // Only folder members retain their pre-review detector label.
                const QString label = assignment.value("person").toString();
                if (!label.isEmpty() && renamed.contains(label))
                    assignment["person"] = renamed.value(label);
                addVideo(assignment);
            }
        }
        else
            ++plan.skipped;
    }
    return plan;
}
