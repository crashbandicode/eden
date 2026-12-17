// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <format>
#include <string>
#include <string_view>

#include "common/logging.h"

// Only the probe targets force-include this header. Route their production socket
// log calls to the capture sink while sharing the real module's classes and levels.
namespace Common::Log {
void RecordProbeMessage(Level level, std::string text);

template <typename... Args>
void ProbeLogMessage(Class, Level level, const char*, unsigned int, const char*,
                     std::format_string<Args...> format, const Args&... args) {
    RecordProbeMessage(level, std::vformat(format.get(), std::make_format_args(args...)));
}
} // namespace Common::Log

#define FmtLogMessage ProbeLogMessage

// Test-side view of the stubbed logging and assert sinks (see stubs.cpp).
namespace TestSupport {

void ClearLog();
bool LogContains(Common::Log::Level level, std::string_view text);
std::size_t LogCount(Common::Log::Level level);
std::size_t SoftAssertCount();

} // namespace TestSupport
