// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <charconv>
#include <exception>
#include <memory>

#include "frontend_common/control/control_jobs.h"

namespace Control {

Jobs::Jobs(Executor executor_, Logger logger_)
    : executor{std::move(executor_)}, logger{std::move(logger_)} {}

Json Jobs::EnqueueAsync(const std::string& method, Operation operation) {
    unsigned long long job{};
    {
        std::scoped_lock lock{mutex};
        if (active_jobs >= MaxActiveJobs) {
            return Error("busy", "Too many pending or modal operations");
        }
        while (static_cast<int>(jobs.size()) >= MaxJobHistory) {
            auto oldest = jobs.begin();
            while (oldest != jobs.end() &&
                   (oldest->second["state"] == "running" || oldest->second["state"] == "queued")) {
                ++oldest;
            }
            if (oldest == jobs.end()) {
                return Error("busy", "Operation history is full");
            }
            jobs.erase(oldest);
        }
        job = next_job++;
        jobs[job] = Json{{"job", std::to_string(job)}, {"method", method}, {"state", "queued"}};
        ++active_jobs;
    }
    executor([this, job, operation = std::move(operation)] {
        {
            std::scoped_lock lock{mutex};
            jobs[job]["state"] = "running";
        }
        logger(Json{{"event", "job_started"}, {"job", std::to_string(job)}});
        // Complete exactly once, even when an operation both completes and throws.
        auto done = std::make_shared<std::once_flag>();
        const Complete complete = [this, job, done](Json response) {
            std::call_once(*done, [&] { Finish(job, std::move(response)); });
        };
        try {
            operation(complete);
        } catch (const std::exception& exception) {
            complete(ExceptionReply(MethodOf(job), exception.what()));
        } catch (...) {
            complete(ExceptionReply(MethodOf(job), nullptr));
        }
    });
    return Success(Json{{"accepted", true}, {"job", std::to_string(job)}});
}

Json Jobs::Enqueue(const std::string& method, std::function<Json()> operation) {
    return EnqueueAsync(method, [op = std::move(operation)](Complete complete) { complete(op()); });
}

std::string Jobs::MethodOf(unsigned long long job) const {
    std::scoped_lock lock{mutex};
    const auto it = jobs.find(job);
    return it == jobs.end() ? std::string{} : it->second.value("method", std::string{});
}

void Jobs::Finish(unsigned long long job, Json response) {
    const bool ok = response.value("ok", false);
    {
        std::scoped_lock lock{mutex};
        --active_jobs;
        auto& entry = jobs[job];
        entry["state"] = ok ? "done" : "error";
        entry["response"] = std::move(response);
    }
    logger(Json{{"event", "job_finished"}, {"job", std::to_string(job)}, {"ok", ok}});
}

Json Jobs::List() const {
    std::scoped_lock lock{mutex};
    Json result = Json::array();
    for (const auto& [id, job] : jobs) {
        result.push_back(job);
    }
    return Success(std::move(result));
}

Json Jobs::Get(const Json& params) const {
    const auto value = params.find("job");
    if (value != params.end() && value->is_string()) {
        const auto& text = value->get_ref<const std::string&>();
        unsigned long long id{};
        const auto [end, failure] = std::from_chars(text.data(), text.data() + text.size(), id);
        if (failure == std::errc{} && end == text.data() + text.size() && !text.empty()) {
            std::scoped_lock lock{mutex};
            if (const auto it = jobs.find(id); it != jobs.end()) {
                return Success(it->second);
            }
        }
    }
    return Error("unknown_job", "Job was not found or has expired");
}

int Jobs::Active() const {
    std::scoped_lock lock{mutex};
    return active_jobs;
}

} // namespace Control
