// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>

#include "frontend_common/control/control_protocol.h"

namespace Core {
class System;
}
namespace Kernel {
class KProcess;
}

namespace Control {

/// trace.*, modules.list, symbols.load and tracepoint.* without Qt: the desktop's ControlTrace and
/// HandleGuestTracepoint (src/yuzu/control_trace.cpp, control_tracepoint.cpp) with the same fields, codes and
/// texts, over the core's GuestTrace/GuestTracepoint/TraceModules. Arming needs x86-64 Dynarmic, as on the
/// desktop: on other hosts (every phone) trace.arm and tracepoint.arm answer *_unsupported with the desktop's text.
/// Call Drain every 20 ms and PollTracepoint every 50 ms (the desktop's timers). Thread-safe.
class Trace {
public:
    /// path_allowed: whether a caller-given run directory or ELF may be used (Android: the app's files only).
    Trace(Core::System& system, std::function<bool(const std::string&)> path_allowed);
    ~Trace();

    [[nodiscard]] Json Handle(const std::string& method, const Json& params);
    [[nodiscard]] Json HandleTracepoint(const std::string& method, const Json& params);
    void Drain();
    bool Flush();
    /// After boot: checks preboot points against the guest and resolves pending targets.
    bool ValidateBoot();
    void BeforeStop();
    void AfterStop();
    void PollTracepoint();
    [[nodiscard]] std::string StartupError() const;
    [[nodiscard]] bool ProcessReady() const;

private:
    Json HandleLocked(const std::string& method, const Json& params);
    Json Configure(const Json& params);
    void Refresh(Kernel::KProcess* process);
    void DrainLocked();

    Core::System& system;
    std::function<bool(const std::string&)> path_allowed;
    mutable std::recursive_mutex mutex;
    std::FILE* output{};
    std::string output_name;
    std::uint64_t cursor{};
    std::uint64_t file_lost{};
    std::string io_error;
    std::string startup_error;
    bool process_ready{};
};

} // namespace Control
