#pragma once

#include "DatabaseManager.h"
#include <QPromise>

struct PeoplePlan
{
    QList<PeopleChange> changes;
    QString error;
    int skipped{0};
    int unchanged{0};
    int replaced{0};
};

// No QObject or DB connection is passed to the pool thread.
PeoplePlan readPeoplePlan(const QString& path, const std::vector<MediaItem>& media,
                          bool onlyUnclassified, const QPromise<PeoplePlan>& job);
