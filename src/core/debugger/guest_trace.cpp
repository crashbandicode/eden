// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <compare>
#include <deque>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include "core/debugger/guest_trace.h"
#include "core/debugger/trace_expression.h"

namespace Core {
namespace {
bool InstructionAddress(u64 address) {
    return address && !(address % 4) && address <= std::numeric_limits<u64>::max() - 4;
}
u32 CaptureSize(const GuestTrace::CaptureSpec& capture) {
    if (capture.type == "bytes" || capture.type == "c-string") return capture.size;
    if (capture.type == "u8" || capture.type == "bool") return 1;
    if (capture.type == "u16") return 2;
    if (capture.type == "u32" || capture.type == "i32" || capture.type == "f32") return 4;
    if (capture.type == "u64") return 8;
    return 0;
}
u64 Little64(const u8* p) {
    u64 value{};
    for (size_t i = 0; i < 8; ++i) value |= u64{p[i]} << (i * 8);
    return value;
}
} // namespace

struct GuestTrace::Impl {
    using Location = std::pair<u64, u64>; // process and instruction address

    struct Invocation {
        u64 process, address, thread, sp;
        auto operator<=>(const Invocation&) const = default;
    };
    using ReturnOrder = std::list<size_t>;
    struct Entry {
        Point point;
        std::vector<TraceExpressions::Expression> expressions;
        std::optional<TraceExpressions::Condition> condition;
        std::map<Invocation, ReturnOrder::iterator> outstanding;
        Clock::time_point window{};
        u32 window_records{};
    };
    struct Targets {
        std::vector<size_t> indices;
        std::optional<u64> revision;
    };
    mutable std::mutex mutex;
    // Slots are appended in arm order and remain valid until Clear.
    std::vector<Entry> points;
    std::map<Location, std::set<size_t>> entries_by_address;
    std::map<Invocation, ReturnOrder> returns;
    std::map<u64, Targets> targets_by_process;
    size_t live_points{}, return_count{};
    std::deque<Record> records;
    u64 next_id{1}, sequence{}, evicted{}, main_thread{};
    std::set<u64> invalidations;
    bool invalidate_all{};

    bool HasWork() const { return live_points != 0 || return_count != 0; }

    void IndexPoint(size_t slot) {
        const auto& point = points[slot].point;
        if (point.state == State::Armed)
            entries_by_address[{point.process_id, point.address}].insert(slot);
        if (!point.config.target.empty() && (point.state == State::Pending || point.state == State::Armed)) {
            auto& targets = targets_by_process[point.process_id];
            targets.indices.push_back(slot);
            targets.revision.reset();
        }
    }

    void RemoveEntryAddress(size_t slot) {
        const auto& point = points[slot].point;
        auto bucket = entries_by_address.find({point.process_id, point.address});
        if (bucket != entries_by_address.end()) {
            bucket->second.erase(slot);
            if (bucket->second.empty()) entries_by_address.erase(bucket);
        }
    }

    void RemoveReturn(Entry& entry, std::map<Invocation, ReturnOrder::iterator>::iterator pending) {
        auto bucket = returns.find(pending->first);
        bucket->second.erase(pending->second);
        if (bucket->second.empty()) returns.erase(bucket);
        entry.outstanding.erase(pending);
        --return_count;
    }

    void RecordHit(Entry& entry, u64 thread_id, u32 core_id, u64 frame_number,
                   const Registers& registers, const MemoryReader& read,
                   Clock::time_point now, bool returning, const Describer& describe) {
        auto& point = entry.point;
        if (point.config.counters_only) return;
        if (now - entry.window >= std::chrono::seconds{1}) {
            entry.window = now;
            entry.window_records = 0;
        }
        if (entry.window_records >= point.config.rate_limit) {
            ++point.dropped;
            return;
        }
        ++entry.window_records;
        Record record;
        record.sequence = ++sequence;
        record.point_id = point.id;
        record.process_id = point.process_id;
        record.thread_id = thread_id;
        record.core_id = core_id;
        record.frame = frame_number;
        record.wall_time_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        record.returning = returning;
        for (const auto index : point.config.registers) {
            record.registers.emplace_back(index, registers[index]);
        }
        // A return always records x0 even if it wasn't selected at entry.
        if (returning && std::ranges::find(point.config.registers, 0) == point.config.registers.end()) {
            record.registers.emplace_back(u8{0}, registers[0]);
        }
        for (size_t i = 0; i < point.config.captures.size(); ++i) {
            Capture capture{point.config.captures[i]};
            const auto size = CaptureSize(capture.spec);
            if (!entry.expressions[i].Evaluate(registers, read, capture.address) ||
                capture.address > std::numeric_limits<u64>::max() - size) {
                capture.error = "address_unavailable";
            } else {
                if (capture.spec.type == "c-string") {
                    for (u32 offset = 0; offset < size; ++offset) {
                        std::array<u8, 1> byte{};
                        if (!read(capture.address + offset, byte)) {
                            capture.bytes.clear();
                            capture.error = "memory_unavailable";
                            break;
                        }
                        capture.bytes.push_back(byte[0]);
                        if (!byte[0]) break;
                    }
                } else {
                    capture.bytes.resize(size);
                    if (!read(capture.address, capture.bytes)) {
                        capture.bytes.clear();
                        capture.error = "memory_unavailable";
                    }
                }
            }
            record.captures.push_back(std::move(capture));
        }
        if (point.config.backtrace) {
            record.backtrace = {registers[32], registers[30]};
            u64 fp = registers[29];
            for (size_t i = 0; i < 14; ++i) {
                std::array<u8, 16> pair{};
                if (!fp || fp % 16 || fp > std::numeric_limits<u64>::max() - pair.size() ||
                    !read(fp, pair)) break;
                record.backtrace.push_back(Little64(pair.data() + 8));
                const auto next = Little64(pair.data());
                if (next <= fp) break;
                fp = next;
            }
        }
        if (records.size() == MaxRecords) {
            records.pop_front();
            ++evicted;
        }
        if (describe) {
            for (const auto address : {registers[32], registers[30]})
                record.locations.emplace_back(address, describe(address));
            for (const auto address : record.backtrace)
                record.locations.emplace_back(address, describe(address));
        }
        records.push_back(std::move(record));
        ++point.recorded;
    }
};

GuestTrace::GuestTrace() : impl{std::make_unique<Impl>()} {}
GuestTrace::~GuestTrace() = default;

std::string GuestTrace::Arm(u64 process_id, const Config& config, u64& id) {
    if ((config.target.empty() ? !InstructionAddress(config.address) : config.address != 0) ||
        config.target.size() > 512 || config.registers.size() > 34 ||
        config.captures.size() > 8 || !config.rate_limit || config.rate_limit > 10000 ||
        (config.counters_only && (config.on_return || !config.captures.empty() || config.backtrace))) {
        return "invalid_trace";
    }
    if (!config.target.empty()) {
        const auto separator = config.target.find_first_of("+!");
        if (separator == std::string::npos || separator == 0 || separator + 1 == config.target.size())
            return "invalid_target";
    }
    std::array<bool, 34> seen{};
    for (const auto index : config.registers) {
        if (index >= seen.size() || seen[index]) return "invalid_registers";
        seen[index] = true;
    }
    Impl::Entry entry;
    entry.point.config = config;
    std::string error;
    size_t total{};
    entry.point.config.captures.clear();
    for (auto capture : config.captures) {
        auto text = capture.expression;
        const auto type = capture.type == "bytes" ? std::string{"raw"} :
                          capture.type == "c-string" ? "c-string(" + std::to_string(capture.size) + ")" : capture.type;
        if (type == "raw" && text.find(':') == std::string::npos && capture.size)
            text += ":" + std::to_string(capture.size);
        auto compiled = TraceExpressions::Capture::Parse(text, type, error);
        const auto size = compiled ? compiled->Size() : 0;
        if (!compiled || !size || size > MaxCaptureBytes ||
            (total += size) > MaxCaptureBytes) return "invalid_capture";
        capture.size = static_cast<u32>(size);
        if (compiled->Type() == TraceExpressions::CaptureType::Raw) capture.type = "bytes";
        if (compiled->Type() == TraceExpressions::CaptureType::CString) capture.type = "c-string";
        entry.expressions.push_back(compiled->Address());
        entry.point.config.captures.push_back(std::move(capture));
    }
    if (!config.condition.empty()) {
        entry.condition = TraceExpressions::Condition::Parse(config.condition, error);
        if (!entry.condition) return "invalid_condition";
    }
    std::scoped_lock lock{impl->mutex};
    if (impl->points.size() == MaxPoints) return "trace_limit";
    entry.point.id = impl->next_id++;
    entry.point.process_id = process_id;
    entry.point.address = config.address;
    entry.point.state = config.address && process_id ? State::Armed : State::Pending;
    id = entry.point.id;
    impl->points.push_back(std::move(entry));
    ++impl->live_points;
    impl->IndexPoint(impl->points.size() - 1);
    active.store(true, std::memory_order_release);
    return {};
}

bool GuestTrace::Disarm(u64 id) {
    std::scoped_lock lock{impl->mutex};
    bool found = !id;
    for (size_t slot = 0; slot < impl->points.size(); ++slot) {
        auto& entry = impl->points[slot];
        if (id && entry.point.id != id) continue;
        if (entry.point.state == State::Armed || entry.point.state == State::Pending)
            --impl->live_points;
        impl->RemoveEntryAddress(slot);
        while (!entry.outstanding.empty()) impl->RemoveReturn(entry, entry.outstanding.begin());
        entry.point.state = State::Disarmed;
        found = true;
    }
    active.store(impl->HasWork(), std::memory_order_release);
    return found;
}

void GuestTrace::Clear() {
    std::scoped_lock lock{impl->mutex};
    impl->points.clear();
    impl->entries_by_address.clear();
    impl->returns.clear();
    impl->targets_by_process.clear();
    impl->live_points = 0;
    impl->return_count = 0;
    // Sequence numbers never reset, so existing readers cannot mistake a new
    // session's record for an already consumed one.
    impl->records.clear();
    impl->invalidations.clear();
    impl->invalidate_all = false;
    active.store(false, std::memory_order_release);
}

void GuestTrace::BeginProcess(u64 process_id) {
    std::scoped_lock lock{impl->mutex};
    impl->main_thread = 0;
    frame.store(0, std::memory_order_relaxed);
    impl->targets_by_process.clear();
    for (size_t slot = 0; slot < impl->points.size(); ++slot) {
        auto& point = impl->points[slot].point;
        if (point.state == State::Pending && !point.process_id) {
            point.process_id = process_id;
            if (point.address) point.state = State::Armed;
        }
        impl->IndexPoint(slot);
    }
    active.store(impl->HasWork(), std::memory_order_release);
}

void GuestTrace::EndProcess() {
    Disarm(0);
}

void GuestTrace::SetMainThread(u64 thread_id) {
    std::scoped_lock lock{impl->mutex};
    impl->main_thread = thread_id;
}

std::vector<GuestTrace::Point> GuestTrace::List() const {
    std::scoped_lock lock{impl->mutex};
    std::vector<Point> result;
    for (const auto& entry : impl->points) result.push_back(entry.point);
    return result;
}

std::vector<u64> GuestTrace::ResolveTargets(u64 process_id, u64 revision, const Resolver& resolve) {
    if (!HasPoints()) return {};
    std::scoped_lock lock{impl->mutex};
    // Preboot targets bind to the first resolving process. Keep the per-process lists in arm order.
    auto unbound = impl->targets_by_process.find(0);
    if (process_id && unbound != impl->targets_by_process.end()) {
        auto& targets = impl->targets_by_process[process_id];
        const auto previous_size = targets.indices.size();
        targets.indices.insert(targets.indices.end(), unbound->second.indices.begin(), unbound->second.indices.end());
        std::inplace_merge(targets.indices.begin(), targets.indices.begin() + previous_size, targets.indices.end());
        impl->targets_by_process.erase(unbound);
        targets.revision.reset();
    }
    auto group = impl->targets_by_process.find(process_id);
    if (group == impl->targets_by_process.end() || group->second.revision == revision) return {};
    group->second.revision = revision;
    std::vector<u64> changed;
    for (const auto slot : group->second.indices) {
        auto& entry = impl->points[slot];
        auto& point = entry.point;
        if (point.state != State::Pending && point.state != State::Armed) continue;
        const auto address = resolve(point.config.target);
        const u64 next = address && InstructionAddress(*address) ? *address : 0;
        if (point.address != next) {
            while (!entry.outstanding.empty()) impl->RemoveReturn(entry, entry.outstanding.begin());
            if (point.address) changed.push_back(point.address);
            if (next) changed.push_back(next);
        }
        if (point.address != next || point.process_id != process_id) {
            impl->RemoveEntryAddress(slot);
            if (next) impl->entries_by_address[{process_id, next}].insert(slot);
        }
        point.process_id = process_id;
        point.address = next;
        point.state = next ? State::Armed : State::Pending;
    }
    for (const auto address : changed) {
        if (impl->invalidate_all) break;
        impl->invalidations.insert(address);
        if (impl->invalidations.size() > 1024) {
            impl->invalidations.clear();
            impl->invalidate_all = true;
        }
    }
    active.store(impl->HasWork(), std::memory_order_release);
    return changed;
}

GuestTrace::Invalidations GuestTrace::TakeInvalidations() {
    std::scoped_lock lock{impl->mutex};
    Invalidations result{impl->invalidate_all, {impl->invalidations.begin(), impl->invalidations.end()}};
    impl->invalidations.clear();
    impl->invalidate_all = false;
    return result;
}

bool GuestTrace::ShouldInstrument(u64 process_id, u64 address) const {
    if (!HasPoints()) return false;
    std::scoped_lock lock{impl->mutex};
    if (impl->entries_by_address.contains({process_id, address})) return true;
    const auto next = impl->returns.lower_bound({process_id, address, 0, 0});
    return next != impl->returns.end() && next->first.process == process_id && next->first.address == address;
}

std::vector<u64> GuestTrace::Hit(u64 process_id, u64 thread_id, u32 core_id,
                               const Registers& registers, const MemoryReader& read,
                               Clock::time_point now, const Describer& describe) {
    if (!HasPoints()) return {};
    std::scoped_lock lock{impl->mutex};
    std::vector<u64> invalidate;
    const Impl::Invocation returned{process_id, registers[32], thread_id, registers[31]};
    if (const auto bucket = impl->returns.find(returned); bucket != impl->returns.end()) {
        // If multiple points share a call, emit their returns newest first, before any entry hits.
        for (auto it = bucket->second.rbegin(); it != bucket->second.rend(); ++it) {
            auto& entry = impl->points[*it];
            impl->RecordHit(entry, thread_id, core_id, frame.load(std::memory_order_relaxed), registers, read, now, true, describe);
            entry.outstanding.erase(returned);
            --impl->return_count;
            if (entry.point.state == State::Completed && entry.outstanding.empty())
                impl->RemoveEntryAddress(*it);
        }
        impl->returns.erase(bucket);
    }
    const Impl::Invocation invocation{process_id, registers[30], thread_id, registers[31]};
    auto bucket = impl->entries_by_address.find({process_id, registers[32]});
    if (bucket != impl->entries_by_address.end()) {
        auto& slots = bucket->second;
        for (auto it = slots.begin(); it != slots.end();) {
            const auto slot = *it++;
            auto& entry = impl->points[slot];
            auto& point = entry.point;
            if (point.config.on_return) {
                if (const auto pending = entry.outstanding.find(invocation); pending != entry.outstanding.end()) {
                    impl->RemoveReturn(entry, pending);
                    ++point.abandoned_returns;
                }
            }
            if (point.state == State::Completed) {
                if (entry.outstanding.empty()) slots.erase(slot);
                continue;
            }
            ++point.hits;
            if (entry.condition && !entry.condition->Evaluate(registers, read, thread_id, impl->main_thread)) continue;
            ++point.matched;
            impl->RecordHit(entry, thread_id, core_id, frame.load(std::memory_order_relaxed), registers, read, now, false, describe);
            if (point.config.on_return) {
                if (impl->return_count == 1024 || !InstructionAddress(registers[30])) {
                    ++point.return_overflow;
                } else {
                    auto& order = impl->returns[invocation];
                    entry.outstanding.emplace(invocation, order.insert(order.end(), slot));
                    ++impl->return_count;
                    invalidate.push_back(registers[30]);
                }
            }
            if (point.config.max_hits && point.matched >= point.config.max_hits) {
                point.state = State::Completed;
                --impl->live_points;
                if (entry.outstanding.empty()) slots.erase(slot);
            }
        }
        if (slots.empty()) impl->entries_by_address.erase(bucket);
    }
    active.store(impl->HasWork(), std::memory_order_release);
    return invalidate;
}

GuestTrace::Batch GuestTrace::Read(u64 after, size_t limit) const {
    std::scoped_lock lock{impl->mutex};
    Batch batch;
    batch.next_sequence = after;
    batch.evicted = impl->evicted;
    if (impl->records.empty() && after < impl->sequence) {
        batch.lost = impl->sequence - after;
        batch.next_sequence = impl->sequence;
    }
    if (!impl->records.empty() && after < impl->records.front().sequence - 1)
        batch.lost = impl->records.front().sequence - 1 - after;
    for (const auto& record : impl->records) {
        if (record.sequence <= after) continue;
        if (batch.records.size() >= std::min(limit, size_t{128})) break;
        batch.records.push_back(record);
        batch.next_sequence = record.sequence;
    }
    return batch;
}

} // namespace Core
