// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <string>

#include "frontend_common/control/control_protocol.h"

namespace Control {

/// The desktop's job model (accepted/job id, jobs.list, jobs.get) without Qt: thread-safe; the frontend's executor
/// decides where an operation runs (the desktop runs them on its GUI thread, Android on the control worker).
class Jobs {
public:
    using Complete = std::function<void(Json)>;
    using Operation = std::function<void(Complete)>;
    using Executor = std::function<void(std::function<void()>)>;
    using Logger = std::function<void(const Json&)>;

    Jobs(Executor executor, Logger logger);

    /// Returns {accepted:true, job} or busy. `method` is recorded; parameters never are.
    [[nodiscard]] Json EnqueueAsync(const std::string& method, Operation operation);
    [[nodiscard]] Json Enqueue(const std::string& method, std::function<Json()> operation);
    [[nodiscard]] Json List() const;
    [[nodiscard]] Json Get(const Json& params) const;
    [[nodiscard]] int Active() const;

private:
    void Finish(unsigned long long job, Json response);
    [[nodiscard]] std::string MethodOf(unsigned long long job) const;

    Executor executor;
    Logger logger;
    mutable std::mutex mutex;
    std::map<unsigned long long, Json> jobs;
    unsigned long long next_job{1};
    int active_jobs{};
};

} // namespace Control
