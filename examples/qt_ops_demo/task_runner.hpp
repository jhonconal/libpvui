#pragma once

#include <QPair>
#include <QString>
#include <QStringList>
#include <cstdint>
#include <functional>
#include <memory>

#include "pvu/pvu.hpp"

enum class OperationType {
    Copy = 0,
    Move = 1,
    Tar = 2,
    Md5sum = 3
};

struct TaskParams {
    OperationType op{OperationType::Copy};
    bool useSimulation{true};
    uint64_t simTotalBytes{64ULL * 1024ULL * 1024ULL};
    int simFileCount{3};
    QStringList sourcePaths;
    QString targetPath;
    bool indeterminate{false};
};

struct TaskResult {
    pvu_status_t status{PVU_OK};
    QString summary;
    QList<QPair<QString, QString>> itemNotes; /* (label, note e.g. md5 hex or stage result) */
};

using TaskLogCallback = std::function<void(const QString& line)>;

TaskResult executeTask(const std::shared_ptr<pvu::Session>& session,
                       const TaskParams& params,
                       const TaskLogCallback& logCb);
