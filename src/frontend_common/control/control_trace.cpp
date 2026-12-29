// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Port of src/yuzu/control_trace.cpp and control_tracepoint.cpp (same fields, codes and texts) to the shared JSON.

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "frontend_common/control/control_trace.h"
// Module-importing Eden headers after every standard header (NDK libc++ with modules).
#include "common/scope_exit.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/debugger/guest_trace.h"
#include "core/debugger/guest_tracepoint.h"
#include "core/debugger/trace_fault.h"
#include "core/debugger/trace_modules.h"
#include "core/hle/kernel/k_process.h"

import common.types;

namespace Control {

namespace {
using GuestTrace = Core::GuestTrace;
using GuestTracepoint = Core::GuestTracepoint;

std::string Hex(u64 value) {
    char text[24];
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

std::string Reg(u8 i) {
    if (i < 31) return "x" + std::to_string(i);
    return i == 31 ? "sp" : i == 32 ? "pc" : "pstate";
}

/// A u64 as a decimal or 0x-hex string, or a JSON integer up to 2^53-1.
bool Number(const Json& value, u64& out) {
    if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        const bool hex = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
        const char* begin = text.data() + (hex ? 2 : 0);
        const char* end = text.data() + text.size();
        if (begin == end || !std::all_of(begin, end, [hex](char c) {
                return hex ? std::isxdigit(static_cast<unsigned char>(c)) != 0
                           : std::isdigit(static_cast<unsigned char>(c)) != 0;
            })) {
            return false;
        }
        unsigned long long parsed{};
        const auto [stop, failure] = std::from_chars(begin, end, parsed, hex ? 16 : 10);
        if (failure != std::errc{} || stop != end) return false;
        out = parsed;
        return true;
    }
    if (!value.is_number()) return false;
    const double n = value.get<double>();
    if (!std::isfinite(n) || n < 0 || n > 9007199254740991.0 || std::trunc(n) != n) return false;
    out = static_cast<u64>(n);
    return true;
}

bool Fields(const Json& object, std::initializer_list<const char*> allowed) {
    for (const auto& item : object.items()) {
        if (std::none_of(allowed.begin(), allowed.end(), [&](const char* key) { return item.key() == key; })) {
            return false;
        }
    }
    return true;
}

Json Fail(std::string_view code = "invalid_trace", std::string_view message = "Invalid tracing fields; inspect schema") {
    return Error(code, message);
}

std::string HexBytes(const u8* data, std::size_t size) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        text.push_back(digits[data[i] >> 4]);
        text.push_back(digits[data[i] & 15]);
    }
    return text;
}

Json Point(const GuestTrace::Point& point) {
    static const char* states[] = {"pending", "armed", "completed", "disarmed"};
    return Json{{"id", std::to_string(point.id)},
                {"process_id", std::to_string(point.process_id)},
                {"address", Hex(point.address)},
                {"target", point.config.target},
                {"state", states[static_cast<int>(point.state)]},
                {"mode", point.config.counters_only ? "counters" : "records"},
                {"hits", std::to_string(point.hits)},
                {"matched", std::to_string(point.matched)},
                {"recorded", std::to_string(point.recorded)},
                {"dropped", std::to_string(point.dropped)},
                {"return_overflow", std::to_string(point.return_overflow)},
                {"abandoned_returns", std::to_string(point.abandoned_returns)}};
}

Json Record(const GuestTrace::Record& record) {
    Json registers = Json::object();
    for (const auto& [index, value] : record.registers) registers[Reg(index)] = Hex(value);
    Json captures = Json::array();
    for (const auto& capture : record.captures) {
        Json item{{"expression", capture.spec.expression},
                  {"type", capture.spec.type},
                  {"address", Hex(capture.address)},
                  {"hex", HexBytes(capture.bytes.data(), capture.bytes.size())},
                  {"error", capture.error}};
        if (capture.error.empty() && capture.spec.type != "bytes") {
            u64 value{};
            for (std::size_t i = 0; i < std::min(capture.bytes.size(), std::size_t{8}); ++i) {
                value |= u64{capture.bytes[i]} << (i * 8);
            }
            if (capture.spec.type == "c-string") {
                const auto* begin = reinterpret_cast<const char*>(capture.bytes.data());
                const std::string bytes(begin, capture.bytes.size());
                const auto nul = bytes.find('\0');
                item["value"] = nul == std::string::npos ? bytes : bytes.substr(0, nul);
                item["terminated"] = nul != std::string::npos;
            } else if (capture.spec.type == "bool") {
                item["value"] = value != 0;
            } else if (capture.spec.type == "i32") {
                item["value"] = std::bit_cast<s32>(static_cast<u32>(value));
            } else if (capture.spec.type == "f32") {
                const float f = std::bit_cast<float>(static_cast<u32>(value));
                item["value"] = std::isfinite(f) ? Json(f) : Json(nullptr);
                if (!std::isfinite(f)) item["decode_error"] = "nonfinite";
            } else {
                item["value"] = std::to_string(value);
            }
        }
        captures.push_back(std::move(item));
    }
    Json backtrace = Json::array();
    for (const auto address : record.backtrace) backtrace.push_back(Hex(address));
    Json locations = Json::object();
    for (const auto& [address, text] : record.locations) locations[Hex(address)] = text;
    return Json{{"schema", 1},
                {"sequence", std::to_string(record.sequence)},
                {"point_id", std::to_string(record.point_id)},
                {"process_id", std::to_string(record.process_id)},
                {"thread_id", std::to_string(record.thread_id)},
                {"core_id", static_cast<int>(record.core_id)},
                {"frame", std::to_string(record.frame)},
                {"wall_time_ns", std::to_string(record.wall_time_ns)},
                {"event", record.returning ? "return" : "entry"},
                {"registers", std::move(registers)},
                {"captures", std::move(captures)},
                {"backtrace", std::move(backtrace)},
                {"locations", std::move(locations)}};
}

[[maybe_unused]] bool ParsePoint(const Json& params, GuestTrace::Config& config) {
    if (!Fields(params, {"address", "target", "registers", "captures", "condition", "mode", "on_return", "backtrace",
                         "max_hits", "rate_limit"})) {
        return false;
    }
    if (params.contains("address") && !Number(params.at("address"), config.address)) return false;
    if (params.contains("target")) {
        if (!params.at("target").is_string()) return false;
        config.target = params.at("target").get<std::string>();
        if (config.target.empty()) return false;
    }
    if (params.contains("registers")) {
        if (!params.at("registers").is_array()) return false;
        config.registers.clear();
        for (const auto& value : params.at("registers")) {
            bool found{};
            for (u8 i = 0; i < 34; ++i) {
                if (value.is_string() && value.get_ref<const std::string&>() == Reg(i)) {
                    config.registers.push_back(i);
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
    }
    if (params.contains("condition")) {
        if (!params.at("condition").is_string()) return false;
        config.condition = params.at("condition").get<std::string>();
    }
    if (params.contains("mode")) {
        if (params.at("mode") != "records" && params.at("mode") != "counters") return false;
        config.counters_only = params.at("mode") == "counters";
    }
    for (const char* key : {"on_return", "backtrace"}) {
        if (params.contains(key) && !params.at(key).is_boolean()) return false;
    }
    config.on_return = params.value("on_return", false);
    config.backtrace = params.value("backtrace", false);
    if (params.contains("max_hits") && !Number(params.at("max_hits"), config.max_hits)) return false;
    u64 rate = config.rate_limit;
    if (params.contains("rate_limit") && !Number(params.at("rate_limit"), rate)) return false;
    if (!rate || rate > 10000) return false;
    config.rate_limit = static_cast<u32>(rate);
    if (params.contains("captures")) {
        if (!params.at("captures").is_array()) return false;
        for (const auto& object : params.at("captures")) {
            if (!object.is_object() || !Fields(object, {"expression", "type", "size"}) || !object.contains("expression") ||
                !object.at("expression").is_string()) {
                return false;
            }
            GuestTrace::CaptureSpec spec;
            spec.expression = object.at("expression").get<std::string>();
            if (object.contains("type")) {
                if (!object.at("type").is_string()) return false;
                spec.type = object.at("type").get<std::string>();
            }
            u64 size = 8;
            if (object.contains("size") && !Number(object.at("size"), size)) return false;
            if (!size || size > GuestTrace::MaxCaptureBytes) return false;
            spec.size = static_cast<u32>(size);
            config.captures.push_back(std::move(spec));
        }
    }
    return true;
}

// --- tracepoint.* (control_tracepoint.cpp) ---

std::string TracepointRegister(u8 index) {
    return Reg(index);
}

std::optional<u8> RegisterIndex(const Json& value) {
    if (!value.is_string()) return {};
    for (u8 index = 0; index < GuestTracepoint::RegisterCount; ++index) {
        if (value.get_ref<const std::string&>() == TracepointRegister(index)) return index;
    }
    return {};
}

Json InvalidTracepoint() {
    return Error("invalid_tracepoint", "Invalid tracepoint fields; inspect schema");
}

Json Describe(const GuestTracepoint::Result& result) {
    const char* state = "idle";
    switch (result.state) {
    case GuestTracepoint::State::Idle: state = "idle"; break;
    case GuestTracepoint::State::Armed: state = "armed"; break;
    case GuestTracepoint::State::Captured: state = "captured"; break;
    case GuestTracepoint::State::Expired: state = "expired"; break;
    case GuestTracepoint::State::Cancelled: state = "cancelled"; break;
    }
    Json registers = Json::object();
    Json selection = Json::array();
    for (std::size_t i = 0; i < result.config.registers.size(); ++i) {
        const auto name = TracepointRegister(result.config.registers[i]);
        selection.push_back(name);
        if (i < result.values.size()) registers[name] = Hex(result.values[i]);
    }
    return Json{{"id", std::to_string(result.id)},
                {"state", state},
                {"address", Hex(result.config.address)},
                {"process_id", std::to_string(result.process_id)},
                {"thread_id", std::to_string(result.thread_id)},
                {"selected_registers", std::move(selection)},
                {"registers", std::move(registers)},
                {"remaining_ms", static_cast<int>(result.remaining_ms)},
                {"max_hits", 1},
                {"automatic_resume", true},
                {"memory", Json{{"address", Hex(result.memory_address)},
                                {"requested_size", static_cast<int>(result.config.memory_size)},
                                {"hex", HexBytes(result.memory.data(), result.memory.size())},
                                {"error", result.memory_error},
                                {"coherence", "cpu_visible_not_globally_atomic"}}}};
}
} // namespace

Trace::Trace(Core::System& system_, std::function<bool(const std::string&)> path_allowed_)
    : system{system_}, path_allowed{std::move(path_allowed_)} {}

Trace::~Trace() {
    std::scoped_lock lock{mutex};
    system.GetGuestTrace().Disarm(0);
    process_ready = false;
    for (std::size_t i = 0; i < GuestTrace::MaxRecords / 128; ++i) DrainLocked();
    if (output) {
        std::fclose(output);
        output = nullptr;
    }
}

std::string Trace::StartupError() const {
    std::scoped_lock lock{mutex};
    return startup_error;
}

bool Trace::ProcessReady() const {
    std::scoped_lock lock{mutex};
    return process_ready;
}

void Trace::BeforeStop() {
    std::scoped_lock lock{mutex};
    process_ready = false;
}

void Trace::AfterStop() {
    std::scoped_lock lock{mutex};
    process_ready = false;
    for (std::size_t i = 0; i < GuestTrace::MaxRecords / 128; ++i) DrainLocked();
}

void Trace::PollTracepoint() {
    system.GetGuestTracepoint().Poll();
}

void Trace::Refresh(Kernel::KProcess* process) {
    if (!process) return;
    auto& trace = system.GetGuestTrace();
    auto& modules = system.GetTraceModules();
    trace.ResolveTargets(process->GetProcessId(), modules.Revision(),
                         [&](const auto& target) { return modules.Resolve(process->GetProcessId(), target); });
    const auto pending = trace.TakeInvalidations();
    if (pending.all) {
        for (std::size_t core = 0; core < Core::Hardware::NUM_CPU_CORES; ++core) {
            if (auto* arm = process->GetArmInterface(core)) arm->ClearInstructionCache();
        }
    } else {
        for (const auto address : pending.addresses) Core::InvalidateInstructionCacheRange(process, address, 4);
    }
}

bool Trace::ValidateBoot() {
    std::scoped_lock guard{mutex};
    auto lifetime = system.TryLockTraceProcess();
    if (!lifetime.owns_lock()) {
        startup_error = "Trace process is shutting down";
        return false;
    }
    auto* process = system.ApplicationProcess();
    if (system.GetGuestTrace().HasPoints() && (!process || !process->Is64Bit() || system.DebuggerEnabled())) {
        system.GetGuestTrace().Disarm(0);
        startup_error = "Preboot tracing requires an AArch64 guest with GDB disabled";
        return false;
    }
    startup_error.clear();
    process_ready = true;
    Refresh(process);
    return true;
}

bool Trace::Flush() {
    std::scoped_lock lock{mutex};
    for (std::size_t i = 0; i < GuestTrace::MaxRecords / 128; ++i) DrainLocked();
    return io_error.empty();
}

void Trace::Drain() {
    std::scoped_lock lock{mutex};
    DrainLocked();
}

void Trace::DrainLocked() {
    if (process_ready) {
        auto lifetime = system.TryLockTraceProcess();
        if (lifetime.owns_lock() && system.IsPoweredOn() && !system.IsShuttingDown()) Refresh(system.ApplicationProcess());
    }
    if (!output || !io_error.empty()) return;
    auto& trace = system.GetGuestTrace();
    const auto batch = trace.Read(cursor);
    std::string bytes;
    if (batch.lost) {
        file_lost += batch.lost;
        bytes += Json{{"schema", 1}, {"event", "loss"}, {"records", std::to_string(batch.lost)}}.dump() + '\n';
    }
    for (const auto& record : batch.records) {
        bytes += Record(record).dump(-1, ' ', false, Json::error_handler_t::replace) + '\n';
    }
    if (bytes.empty()) return;
    if (std::fwrite(bytes.data(), 1, bytes.size(), output) != bytes.size() || std::fflush(output) != 0) {
        io_error = "Cannot write the trace output";
        trace.Disarm(0);
        return;
    }
    cursor = batch.next_sequence;
}

Json Trace::Configure(const Json& params) {
    if (!Fields(params, {"run_directory", "label"}) || !params.contains("run_directory") ||
        !params.at("run_directory").is_string() || !params.contains("label") || !params.at("label").is_string()) {
        return Fail();
    }
    if (system.IsPoweredOn() || output) return Fail("trace_busy", "Configure once before boot");
    const auto directory = params.at("run_directory").get<std::string>();
    const auto label = params.at("label").get<std::string>();
    // ^[A-Za-z0-9][A-Za-z0-9_.-]{0,79}$
    const bool label_ok = !label.empty() && label.size() <= 80 && std::isalnum(static_cast<unsigned char>(label[0])) &&
                          std::all_of(label.begin(), label.end(), [](char c) {
                              return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-';
                          });
    std::error_code code;
    if (!std::filesystem::path(directory).is_absolute() || !std::filesystem::is_directory(directory, code) ||
        !label_ok || !path_allowed(directory + "/")) {
        return Fail();
    }
    const auto file = (std::filesystem::path(directory) / (label + ".trace.jsonl")).string();
    if (std::filesystem::exists(file, code)) return Fail("trace_output", "The trace output file already exists");
    output = std::fopen(file.c_str(), "wb");
    if (!output) return Fail("trace_output", "Cannot create the trace output file");
    output_name = file;
    return Success(Json{{"path", file}});
}

Json Trace::Handle(const std::string& method, const Json& params) {
    std::scoped_lock lock{mutex};
    return HandleLocked(method, params);
}

Json Trace::HandleLocked(const std::string& method, const Json& params) {
    auto lifetime = system.TryLockTraceProcess();
    if (!lifetime.owns_lock()) return Fail("trace_busy", "Main process teardown is in progress");
    auto& trace = system.GetGuestTrace();
    auto& modules = system.GetTraceModules();
    auto* process = process_ready && system.IsPoweredOn() && !system.IsShuttingDown() ? system.ApplicationProcess() : nullptr;
    const u64 pid = process ? process->GetProcessId() : 0;
#ifdef ARCHITECTURE_x86_64
    constexpr bool supported = true;
#else
    constexpr bool supported = false;
#endif
    if (method == "trace.unmapped_access") {
        if (!Fields(params, {"mode", "modules"}) || (params.contains("mode") && !params.at("mode").is_string())) return Fail();
        std::vector<std::string> selected;
        if (params.contains("modules")) {
            const auto& value = params.at("modules");
            if (!value.is_array() || params.value("mode", std::string{}) != "fault") {
                return Fail("invalid_trace", "modules requires mode fault and an array of module names");
            }
            if (value.size() > 64) return Fail("invalid_trace", "At most 64 fault modules");
            for (const auto& name : value) {
                if (!name.is_string() || !Core::TraceModules::ValidSelector(name.get<std::string>())) {
                    return Fail("invalid_trace", "Invalid fault module name");
                }
                selected.push_back(name.get<std::string>());
            }
        }
        auto& state = system.GetUnmappedAccess();
        if (params.contains("mode")) {
            if (system.IsPoweredOn()) return Fail("trace_busy", "Select unmapped access mode before boot");
            const auto mode = params.at("mode").get<std::string>();
            if (mode != "log" && mode != "fault") return Fail();
            if (mode == "fault" && !supported) {
                return Fail("fault_unsupported", "Diagnostic stop requires the x64 Dynarmic AArch64 backend");
            }
            state.Configure(mode == "fault" ? Core::TraceFault::Mode::Fault : Core::TraceFault::Mode::Log,
                            std::move(selected));
        }
        const auto status = state.Inspect();
        const bool trace_pc = system.WantsMemoryCallbackPc();
        Json result{{"mode", state.GetMode() == Core::TraceFault::Mode::Fault ? "fault" : "log"},
                    {"run_mode", status.mode == Core::TraceFault::Mode::Fault ? "fault" : "log"},
                    {"modules", state.GetFaultModules()},
                    {"run_modules", status.fault_modules},
                    {"pc_quality", !trace_pc ? "unavailable"
                                   : supported && (!process || process->Is64Bit()) ? "exact"
                                                                                    : "sampled_not_fault_site"},
                    {"fault_supported", supported},
                    {"fault_semantics", "diagnostic_stop_not_guest_exception"},
                    {"total", std::to_string(status.total)},
                    {"emitted", std::to_string(status.emitted)},
                    {"suppressed", std::to_string(status.suppressed)}};
        if (status.fault) {
            const auto& fault = *status.fault;
            Json registers = Json::object();
            for (u8 i = 0; i < fault.registers.size(); ++i) registers[Reg(i)] = Hex(fault.registers[i]);
            result["fault"] = Json{{"address", Hex(fault.access.address)},
                                   {"width", static_cast<int>(fault.access.size * 8)},
                                   {"access", fault.access.kind == Core::TraceFault::AccessKind::Read ? "read" : "write"},
                                   {"process_id", std::to_string(fault.process_id)},
                                   {"thread_id", std::to_string(fault.thread_id)},
                                   {"core_id", static_cast<int>(fault.core_id)},
                                   {"pc", Hex(fault.pc)},
                                   {"registers", std::move(registers)},
                                   {"description", fault.description},
                                   {"stop_requested", true},
                                   {"stopped", fault.stopped}};
        }
        return Success(std::move(result));
    }
    if (method == "trace.configure") return Configure(params);
    if (method == "trace.list" || method == "trace.counters") {
        if (!params.empty()) return Fail();
        Json points = Json::array();
        for (const auto& point : trace.List()) points.push_back(Point(point));
        return Success(Json{{"points", std::move(points)},
                            {"output", output_name},
                            {"output_error", io_error},
                            {"boot_error", startup_error},
                            {"file_lost", std::to_string(file_lost)}});
    }
    if (method == "trace.read") {
        u64 after{}, limit{128};
        if (!Fields(params, {"after", "limit"}) || (params.contains("after") && !Number(params.at("after"), after)) ||
            (params.contains("limit") && !Number(params.at("limit"), limit)) || !limit || limit > 128) {
            return Fail();
        }
        const auto batch = trace.Read(after, static_cast<std::size_t>(limit));
        Json records = Json::array();
        for (const auto& record : batch.records) records.push_back(Record(record));
        return Success(Json{{"records", std::move(records)},
                            {"next", std::to_string(batch.next_sequence)},
                            {"lost", std::to_string(batch.lost)},
                            {"evicted", std::to_string(batch.evicted)}});
    }
    if (method == "trace.disarm") {
        u64 id{};
        if (!Fields(params, {"id"}) || (params.contains("id") && !Number(params.at("id"), id))) return Fail();
        const auto points = trace.List();
        if (!trace.Disarm(id)) return Fail("trace_not_found", "Unknown point ID");
        if (process && system.IsPoweredOn() && !system.IsShuttingDown()) {
            for (const auto& point : points) {
                if (point.address && (!id || point.id == id)) Core::InvalidateInstructionCacheRange(process, point.address, 4);
            }
        }
        return Success();
    }
    if (method == "trace.clear") {
        if (!params.empty()) return Fail();
        if (system.IsPoweredOn()) return Fail("trace_busy", "Stop the guest before clearing trace state");
        for (std::size_t i = 0; i < GuestTrace::MaxRecords / 128; ++i) DrainLocked();
        if (!io_error.empty()) return Fail("trace_output", io_error);
        trace.Clear();
        return Success();
    }
    if (method == "modules.list") {
        if (!params.empty()) return Fail();
        Json result = Json::array();
        for (const auto& module : modules.List(pid)) {
            result.push_back(Json{{"name", module.name},
                                  {"build_id", module.build_id},
                                  {"base", Hex(module.base)},
                                  {"size", std::to_string(module.size)}});
        }
        return Success(Json{{"modules", std::move(result)}});
    }
    if (method == "symbols.load") {
        if (!Fields(params, {"module", "elf"}) || !params.contains("module") || !params.at("module").is_string() ||
            !params.contains("elf") || !params.at("elf").is_string()) {
            return Fail();
        }
        const auto elf = params.at("elf").get<std::string>();
        if (!path_allowed(elf)) return Fail("symbols_invalid", "The ELF must be under the app's files directory");
        const auto error = modules.LoadSymbols(params.at("module").get<std::string>(), elf);
        if (!error.empty()) return Fail("symbols_invalid", error);
        Refresh(process);
        return Success();
    }
    if (method != "trace.arm") return Fail("unknown_method", "Unknown tracing method");
#ifndef ARCHITECTURE_x86_64
    return Fail("trace_unsupported", "Tracing requires AArch64 guests on x86-64 Dynarmic");
#else
    if ((system.IsPoweredOn() && (!process_ready || system.IsShuttingDown())) || system.DebuggerEnabled() ||
        (process && !process->Is64Bit())) {
        return Fail("trace_unsupported", "Tracing requires an AArch64 guest with GDB disabled");
    }
    GuestTrace::Config config;
    if (!ParsePoint(params, config)) return Fail();
    if (!config.counters_only && !output) {
        return Fail("trace_output", "Use trace.configure before boot to select the run directory and label");
    }
    if (!io_error.empty()) return Fail("trace_output", io_error);
    if (config.address && process && !process->GetMemory().IsValidVirtualAddressRange(config.address, 4)) {
        return Fail("trace_unmapped", "Absolute address is unmapped");
    }
    // Drain old translations before acknowledging a live arm.
    auto stall = process ? system.StallApplication() : std::unique_lock<std::mutex>{};
    SCOPE_EXIT {
        if (stall.owns_lock()) system.UnstallApplication();
    };
    u64 id{};
    const auto error = trace.Arm(pid, config, id);
    if (!error.empty()) return Fail(error);
    Refresh(process);
    if (process && config.address) Core::InvalidateInstructionCacheRange(process, config.address, 4);
    return Success(Json{{"id", std::to_string(id)}});
#endif
}

Json Trace::HandleTracepoint(const std::string& method, const Json& params) {
    auto& trace = system.GetGuestTracepoint();
    if (method == "tracepoint.status" || method == "tracepoint.cancel") {
        if (!params.empty()) return InvalidTracepoint();
        if (method == "tracepoint.cancel") trace.Cancel();
        return Success(Describe(trace.Status()));
    }
    if (method != "tracepoint.arm") {
        return Error("unknown_method", "Unknown tracepoint method");
    }
    if (!Fields(params, {"address", "registers", "memory_address", "memory_register", "memory_offset", "memory_size",
                         "timeout_ms"})) {
        return InvalidTracepoint();
    }
    GuestTracepoint::Config config;
    if (!params.contains("address") || !Number(params.at("address"), config.address) || !config.address ||
        config.address % 4 || config.address > std::numeric_limits<u64>::max() - 4) {
        return InvalidTracepoint();
    }
    const auto selection = params.value("registers", Json());
    if (!selection.is_array() || selection.empty() || selection.size() > GuestTracepoint::RegisterCount) {
        return InvalidTracepoint();
    }
    for (const auto& value : selection) {
        const auto reg = RegisterIndex(value);
        if (!reg) return InvalidTracepoint();
        config.registers.push_back(*reg);
    }
    const bool fixed = params.contains("memory_address");
    const bool indirect = params.contains("memory_register");
    if (fixed && indirect) return InvalidTracepoint();
    if (fixed && !Number(params.at("memory_address"), config.memory_address)) return InvalidTracepoint();
    if (indirect) {
        config.memory_register = RegisterIndex(params.at("memory_register"));
        if (!config.memory_register || *config.memory_register == 33) return InvalidTracepoint();
    }
    const bool has_memory = fixed || indirect;
    u64 size = has_memory ? 64 : 0;
    if (params.contains("memory_size") && !Number(params.at("memory_size"), size)) return InvalidTracepoint();
    if (size > GuestTracepoint::MaxMemoryBytes || (has_memory ? size == 0 : size != 0)) return InvalidTracepoint();
    config.memory_size = static_cast<u32>(size);
    if (params.contains("memory_offset")) {
        const auto& offset = params.at("memory_offset");
        if (!has_memory || !offset.is_number()) return InvalidTracepoint();
        const double number = offset.get<double>();
        if (!std::isfinite(number) || number != std::trunc(number) || number < -1048576 || number > 1048576) {
            return InvalidTracepoint();
        }
        config.memory_offset = static_cast<s64>(number);
    }
    u64 timeout = config.timeout_ms;
    if (params.contains("timeout_ms") && !Number(params.at("timeout_ms"), timeout)) return InvalidTracepoint();
    if (!timeout || timeout > GuestTracepoint::MaxTimeoutMs) return InvalidTracepoint();
    config.timeout_ms = static_cast<u32>(timeout);
#ifndef ARCHITECTURE_x86_64
    return Error("tracepoint_unsupported", "Tracepoints currently require x86-64 Dynarmic and an AArch64 guest");
#else
    auto lifetime = system.TryLockTraceProcess();
    if (!lifetime.owns_lock()) {
        return Error("trace_busy", "Main process teardown is in progress");
    }
    auto* process = system.ApplicationProcess();
    if (!system.IsPoweredOn() || system.IsShuttingDown() || system.IsPaused() || !process) {
        return Error("not_running", "A game must be running");
    }
    if (!process->Is64Bit() || system.DebuggerEnabled()) {
        return Error("tracepoint_unsupported", "Requires an AArch64 guest with the GDB stub disabled");
    }
    if (!process->GetMemory().IsValidVirtualAddressRange(config.address, sizeof(u32))) {
        return Error("tracepoint_unmapped", "Tracepoint address is unmapped");
    }
    auto stall = system.StallApplication();
    SCOPE_EXIT {
        system.UnstallApplication();
    };
    const auto error = trace.Arm(process->GetProcessId(), config);
    if (!error.empty()) {
        return Error(error, "Invalid parameters or another tracepoint is armed");
    }
    Core::InvalidateInstructionCacheRange(process, config.address, sizeof(u32));
    return Success(Describe(trace.Status()));
#endif
}

} // namespace Control
