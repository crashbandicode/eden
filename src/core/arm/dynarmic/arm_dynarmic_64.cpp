// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "common/gpu_write_read_trace.h"
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include "core/arm/dynarmic/arm_dynarmic.h"
#include "core/arm/dynarmic/arm_dynarmic_64.h"
#include "core/arm/dynarmic/dynarmic_exclusive_monitor.h"
#include "core/core_timing.h"
#include "core/debugger/guest_tracepoint.h"
#include "core/debugger/guest_trace.h"
#include "core/debugger/trace_modules.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "dynarmic/interface/A64/config.h"

import common.memory;
import common.settings;

namespace Core {

using namespace Common::Literals;

DynarmicCallbacks64::DynarmicCallbacks64(ArmDynarmic64& parent, Kernel::KProcess* process)
    : m_parent{parent}, m_memory(process->GetMemory())
    , m_process(process), m_debugger_enabled{parent.m_system.DebuggerEnabled()}
{}

u64 DynarmicCallbacks64::MemoryRead(u64 vaddr, size_t size) {
    const TraceFault::AccessScope fault_scope{FaultContext()};
    const bool trace = Common::GpuWriteReadTrace::Enabled();
    Common::GpuWriteReadTrace::AccessScope scope{{
        .origin = Common::GpuWriteReadTrace::Origin::GuestA64,
        .access_va = vaddr, .access_size = size,
        .pc = trace ? m_parent.m_jit->GetPC() : 0,
        .lr = trace ? m_parent.m_jit->GetRegister(30) : 0,
        .process = trace ? m_process->GetProcessId() : 0,
        .core = static_cast<u32>(m_parent.m_core_index)}};
    if (!CheckMemoryAccess(vaddr, size, Kernel::DebugWatchpointType::Read)) return 0;
    switch (size) {
    case sizeof(u64): return m_memory.Read64(vaddr);
    case sizeof(u32): return m_memory.Read32(vaddr);
    case sizeof(u16): return m_memory.Read16(vaddr);
    case sizeof(u8): return m_memory.Read8(vaddr);
    default: UNREACHABLE();
    }
}
Dynarmic::A64::Vector DynarmicCallbacks64::MemoryRead128(u64 vaddr) {
    const TraceFault::AccessScope fault_scope{FaultContext()};
    const bool trace = Common::GpuWriteReadTrace::Enabled();
    Common::GpuWriteReadTrace::AccessScope scope{{
        .origin = Common::GpuWriteReadTrace::Origin::GuestA64,
        .access_va = vaddr, .access_size = 16,
        .pc = trace ? m_parent.m_jit->GetPC() : 0,
        .lr = trace ? m_parent.m_jit->GetRegister(30) : 0,
        .process = trace ? m_process->GetProcessId() : 0,
        .core = static_cast<u32>(m_parent.m_core_index)}};
    if (!CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Read)) return {};
    return {m_memory.Read64(vaddr), m_memory.Read64(vaddr + 8)};
}

std::optional<u32> DynarmicCallbacks64::MemoryReadCode(u64 vaddr) {
    Common::GpuWriteReadTrace::AccessScope scope{{
        .origin = Common::GpuWriteReadTrace::Origin::CodeFetch,
        .access_va = vaddr, .access_size = sizeof(u32)}};
    if (!m_memory.IsValidVirtualAddressRange(vaddr, sizeof(u32)))
        return std::nullopt;
    auto const aligned_vaddr = vaddr & ~Core::Memory::YUZU_PAGEMASK;
    if (last_code_addr != aligned_vaddr) {
        m_memory.ReadBlock(aligned_vaddr, &cached_code_page, sizeof(cached_code_page));
        last_code_addr = aligned_vaddr;
    }
    return cached_code_page.inst[(vaddr & Core::Memory::YUZU_PAGEMASK) / sizeof(u32)];
}

bool DynarmicCallbacks64::IsTracepoint(u64 vaddr) {
    auto& system = m_parent.m_system;
    auto& trace = system.GetGuestTrace();
    if (trace.HasPoints()) {
        auto& modules = system.GetTraceModules();
        trace.ResolveTargets(m_process->GetProcessId(), modules.Revision(), [&](const auto& target) {
            return modules.Resolve(m_process->GetProcessId(), target);
        });
    }
    return system.GetGuestTracepoint().ShouldInstrument(m_process->GetProcessId(), vaddr) ||
           trace.ShouldInstrument(m_process->GetProcessId(), vaddr);
}

void DynarmicCallbacks64::MemoryWrite(Dynarmic::A64::VAddr vaddr, u64 value, std::size_t size) {
    const TraceFault::AccessScope fault_scope{FaultContext()};
    if (CheckMemoryAccess(vaddr, size, Kernel::DebugWatchpointType::Write)) {
        switch (size) {
        case sizeof(u64): return m_memory.Write64(vaddr, u64(value));
        case sizeof(u32): return m_memory.Write32(vaddr, u32(value));
        case sizeof(u16): return m_memory.Write16(vaddr, u16(value));
        case sizeof(u8): return m_memory.Write8(vaddr, u8(value));
        default: UNREACHABLE();
        }
    }
}
void DynarmicCallbacks64::MemoryWrite128(u64 vaddr, Dynarmic::A64::Vector value) {
    const TraceFault::AccessScope fault_scope{FaultContext()};
    if (CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Write)) {
        m_memory.Write64(vaddr, value[0]);
        m_memory.Write64(vaddr + 8, value[1]);
    }
}

bool DynarmicCallbacks64::MemoryWriteExclusive8(u64 vaddr, std::uint8_t value, std::uint8_t expected) {
    const TraceFault::AccessScope fault_scope{FaultContext()};
    return CheckMemoryAccess(vaddr, 1, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive8(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive16(u64 vaddr, std::uint16_t value, std::uint16_t expected) {
    const TraceFault::AccessScope fault_scope{FaultContext()};
    return CheckMemoryAccess(vaddr, 2, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive16(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive32(u64 vaddr, std::uint32_t value, std::uint32_t expected) {
    const TraceFault::AccessScope fault_scope{FaultContext()};
    return CheckMemoryAccess(vaddr, 4, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive32(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive64(u64 vaddr, std::uint64_t value, std::uint64_t expected) {
    const TraceFault::AccessScope fault_scope{FaultContext()};
    return CheckMemoryAccess(vaddr, 8, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive64(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive128(u64 vaddr, Dynarmic::A64::Vector value, Dynarmic::A64::Vector expected) {
    const TraceFault::AccessScope fault_scope{FaultContext()};
    return CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive128(vaddr, value, expected);
}

void DynarmicCallbacks64::InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, u64 value) {
    last_code_addr = u64(-1); //invalidate cached page
    switch (op) {
    case Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU: {
        static constexpr u64 ICACHE_LINE_SIZE = 64;
        const u64 cache_line_start = value & ~(ICACHE_LINE_SIZE - 1);
        m_parent.InvalidateCacheRange(cache_line_start, ICACHE_LINE_SIZE);
        break;
    }
    case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoU:
        m_parent.ClearInstructionCache();
        break;
    case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoUInnerSharable:
    default:
        LOG_DEBUG(Core_ARM, "Unprocesseed instruction cache operation: {}", op);
        break;
    }
    m_parent.m_jit->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
}

void DynarmicCallbacks64::ExceptionRaised(u64 pc, Dynarmic::A64::Exception exception) {
    switch (exception) {
    case Dynarmic::A64::Exception::Tracepoint:
        // Read the complete context only after Run returns: host FP exception
        // flags are synchronized at that boundary.
        m_parent.m_jit->HaltExecution(Tracepoint);
        return;
    case Dynarmic::A64::Exception::WaitForInterrupt:
    case Dynarmic::A64::Exception::WaitForEvent:
    case Dynarmic::A64::Exception::SendEvent:
    case Dynarmic::A64::Exception::SendEventLocal:
    case Dynarmic::A64::Exception::Yield:
        LOG_TRACE(Core_ARM, "ExceptionRaised(exception = {}, pc = {:08X}, code = {:08X}, cached = {:08X})", std::size_t(exception), pc, m_memory.Read32(pc), MemoryReadCode(pc).value_or(0));
        return;
    case Dynarmic::A64::Exception::NoExecuteFault:
        LOG_CRITICAL(Core_ARM, "Cannot execute instruction at unmapped address {:#016x}", pc);
        ReturnException(pc, PrefetchAbort);
        return;
    default:
        if (m_debugger_enabled) {
            ReturnException(pc, InstructionBreakpoint);
        } else {
            m_parent.LogBacktrace(m_process);
            LOG_CRITICAL(Core_ARM, "ExceptionRaised(exception = {}, pc = {:08X}, code = {:08X})", static_cast<std::size_t>(exception), pc, m_memory.Read32(pc));
        }
    }
}

void DynarmicCallbacks64::CallSVC(u32 svc) {
    m_parent.m_svc = svc;
    m_parent.m_jit->HaltExecution(SupervisorCall);
}

void DynarmicCallbacks64::AddTicks(u64 ticks) {
    ASSERT(!m_parent.m_uses_wall_clock && "Dynarmic ticking disabled");
    // Divide the number of ticks by the amount of CPU cores. TODO(Subv): This yields only a
    // rough approximation of the amount of executed ticks in the system, it may be thrown off
    // if not all cores are doing a similar amount of work. Instead of doing this, we should
    // device a way so that timing is consistent across all cores without increasing the ticks 4
    // times.
    u64 amortized_ticks = ticks / Core::Hardware::NUM_CPU_CORES;
    // Always execute at least one tick.
    amortized_ticks = std::max<u64>(amortized_ticks, 1);
    m_parent.m_system.CoreTiming().AddTicks(amortized_ticks);
}

u64 DynarmicCallbacks64::GetTicksRemaining() {
    ASSERT(!m_parent.m_uses_wall_clock && "Dynarmic ticking disabled");
    return std::max<s64>(m_parent.m_system.CoreTiming().downcount, 0);
}

u64 DynarmicCallbacks64::GetCNTPCT() {
    return m_parent.m_system.CoreTiming().GetClockTicks();
}

TraceFault::Context DynarmicCallbacks64::FaultContext() {
    TraceFault::Context context;
    context.memory = &m_memory;
    context.process_id = m_process->GetProcessId();
    context.thread_id = m_parent.m_running_thread_id;
    context.core_id = static_cast<u32>(m_parent.m_core_index);
    context.user = this;
    context.sample = [](void* user, TraceFault::Context& out) {
        const auto& self = *static_cast<DynarmicCallbacks64*>(user);
        out.lr = self.m_parent.m_jit->GetRegister(30);
        out.fp = self.m_parent.m_jit->GetRegister(29);
        out.sp = self.m_parent.m_jit->GetSP();
#ifdef ARCHITECTURE_x86_64
        if (self.m_precise_memory_callback_pc && self.m_parent.m_system.WantsMemoryCallbackPc()) {
            out.pc = self.m_parent.m_jit->GetPC();
            out.pc_quality = TraceFault::Quality::Exact;
        }
#else
        if (self.m_parent.m_system.WantsMemoryCallbackPc()) {
            out.pc = self.m_parent.m_jit->GetPC();
            out.pc_quality = TraceFault::Quality::Sampled;
        }
#endif
        out.registers_quality = self.m_parent.m_system.GetUnmappedAccess().GetMode() == TraceFault::Mode::Fault
            ? TraceFault::Quality::Exact : TraceFault::Quality::Sampled;
    };
    context.read = [](void* user, u64 address, std::span<u8> bytes) {
        return static_cast<DynarmicCallbacks64*>(user)->m_memory.ReadBlockForDiagnostic(address, bytes);
    };
    context.resolve = [](void* user, u64 process_id, u64 address) -> std::string {
        const auto& self = *static_cast<DynarmicCallbacks64*>(user);
        const auto description = self.m_parent.m_system.GetTraceModules().Describe(process_id, address);
        return description ? description->text : std::string{};
    };
    return context;
}

bool DynarmicCallbacks64::CheckMemoryAccess(u64 addr, u64 size, Kernel::DebugWatchpointType type) {
    // Match Memory::GetPointerImpl's existing upper-16-bit normalization. Keep
    // the supplied address in the receipt; mapped tagged aliases remain valid.
    const u64 normalized = addr & 0xffffffffffffULL;
    if (!m_memory.IsValidVirtualAddressRange(normalized, size)) {
        auto& state = m_parent.m_system.GetUnmappedAccess();
        const bool emit = state.Count();
        const bool fault_mode = state.GetMode() == TraceFault::Mode::Fault;
        bool fault = fault_mode;
        if (fault_mode) {
            // Callback PCs are precise, so this is the faulting instruction, not its caller.
            const auto selected = state.RunFaultModules();
            fault = selected->empty() || m_parent.m_system.GetTraceModules().Selects(
                m_process->GetProcessId(), m_parent.m_jit->GetPC(), *selected);
        }
        const TraceFault::Access access{addr, size, type == Kernel::DebugWatchpointType::Read
            ? TraceFault::AccessKind::Read : TraceFault::AccessKind::Write};
        if (emit || fault) {
            const auto description = TraceFault::DescribeUnmapped(&m_memory, access);
            if (fault) {
                TraceFault::State::Record record{.access = access,
                    .process_id = m_process->GetProcessId(), .thread_id = m_parent.m_running_thread_id,
                    .pc = m_parent.m_jit->GetPC(), .core_id = static_cast<u32>(m_parent.m_core_index)};
                for (size_t i = 0; i < 31; ++i) record.registers[i] = m_parent.m_jit->GetRegister(i);
                record.registers[31] = m_parent.m_jit->GetSP();
                record.registers[32] = record.pc;
                record.registers[33] = m_parent.m_jit->GetPstate();
                record.description = description;
                state.Capture(std::move(record));
            }
            if (emit) {
                const auto counts = state.Inspect();
                LOG_ERROR(HW_Memory, "Unmapped {}{} @ {:#x} {} mode={} total={} suppressed={}",
                    type == Kernel::DebugWatchpointType::Read ? "Read" : "Write", size * 8,
                    addr, description, fault ? "diagnostic_stop" : fault_mode ? "log_module_not_selected" : "log",
                    counts.total, counts.suppressed);
            }
        }
        if (fault) m_parent.m_jit->HaltExecution(DataAbort | UnmappedStop);
        return false;
    }

    if (!m_debugger_enabled) {
        return true;
    }

    const auto match{m_parent.MatchingWatchpoint(normalized, size, type)};
    if (match) {
        ASSERT(m_parent.m_jit->ChecksHaltOnMemoryAccess());
        m_parent.m_halted_watchpoint = match;
        m_parent.m_jit->HaltExecution(DataAbort);
        return false;
    }

    return true;
}

void DynarmicCallbacks64::ReturnException(u64 pc, Dynarmic::HaltReason hr) {
    m_parent.GetContext(m_parent.m_breakpoint_context);
    m_parent.m_breakpoint_context.pc = pc;
    m_parent.m_jit->HaltExecution(hr);
}

void ArmDynarmic64::MakeJit(Common::PageTable* page_table, std::size_t address_space_bits) {
    Dynarmic::A64::UserConfig config;

    // Callbacks
    config.callbacks = std::addressof(*m_cb);

    // Memory
    if (page_table) {
        // Dynarmic will not write to the page table, const_cast is safe here
        config.page_table = reinterpret_cast<void**>(
            const_cast<Common::PageTable::PageEntryData*>(page_table->entries.data()));
        config.page_table_address_space_bits = std::uint32_t(address_space_bits);
        config.page_table_pointer_mask = Common::PageTable::ATTRIBUTE_MASK;
        config.page_table_marked_bit = uint8_t(0);
        config.silently_mirror_page_table = false;
        config.absolute_offset_page_table = true;
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;

        config.fastmem_pointer = page_table->fastmem_arena ?
            std::optional<uintptr_t>{reinterpret_cast<uintptr_t>(page_table->fastmem_arena)} :
            std::nullopt;
        config.fastmem_address_space_bits = std::uint32_t(address_space_bits);
        config.silently_mirror_fastmem = false;

        config.fastmem_exclusive_access = config.fastmem_pointer != std::nullopt;
        config.recompile_on_exclusive_fastmem_failure = true;

        if (reinterpret_cast<u64>(m_system.DeviceMemory().buffer.BackingBasePointer() +
            Kernel::Board::Nintendo::Nx::KSystemControl::Init::GetIntendedMemorySize()) < (1ULL << 39)) {
            // Systems like FreeBSD allocate memory really low by default, and since we pack our page table entries,
            // we have to manually sign extend when our actual pointer is negative.
            config.page_table_sign_extension = std::uint8_t(Common::PageTable::SIGN_BIT);
        }
    }

    // Multi-process state
    config.processor_id = std::uint8_t(m_core_index);
    config.global_monitor = &m_exclusive_monitor.monitor;

    // System registers
    config.tpidrro_el0 = &m_cb->m_tpidrro_el0;
    config.tpidr_el0 = &m_cb->m_tpidr_el0;
    config.dczid_el0 = 4;
    config.ctr_el0 = 0x8444c004;
    config.cntfrq_el0 = Hardware::CNTFREQ;

    // Unpredictable instructions
    config.define_unpredictable_behaviour = true;

    // Timing
    config.wall_clock_cntpct = m_uses_wall_clock;
    config.enable_cycle_counting = !m_uses_wall_clock;

    // Code cache size
#if defined(ARCHITECTURE_arm64) || defined(__sun__) || defined(__NetBSD__) || defined(__DragonFly__) || defined(__OpenBSD__)
    config.code_cache_size = std::uint32_t(128_MiB);
#else
    config.code_cache_size = std::uint32_t(512_MiB);
#endif

    // null_jit
    if (!page_table) {
        // Don't waste too much memory on null_jit
        config.code_cache_size = std::uint32_t(8_MiB);
    }

    switch (Settings::values.cpu_accuracy.GetValue()) {
    // Debug mode
    case Settings::CpuAccuracy::Debugging:
        if (!Settings::values.cpuopt_page_tables) {
            config.page_table = nullptr;
        }
        if (!Settings::values.cpuopt_block_linking) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::BlockLinking;
        }
        if (!Settings::values.cpuopt_return_stack_buffer) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ReturnStackBuffer;
        }
        if (!Settings::values.cpuopt_fast_dispatcher) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::FastDispatch;
        }
        if (!Settings::values.cpuopt_context_elimination) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::GetSetElimination;
        }
        if (!Settings::values.cpuopt_const_prop) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ConstProp;
        }
        if (!Settings::values.cpuopt_misc_ir) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::MiscIROpt;
        }
        if (!Settings::values.cpuopt_reduce_misalign_checks) {
            config.only_detect_misalignment_via_page_table_on_page_boundary = false;
        }
        if (!Settings::values.cpuopt_fastmem) {
            config.fastmem_pointer = std::nullopt;
            config.fastmem_exclusive_access = false;
        }
        if (!Settings::values.cpuopt_fastmem_exclusives) {
            config.fastmem_exclusive_access = false;
        }
        if (!Settings::values.cpuopt_recompile_exclusives) {
            config.recompile_on_exclusive_fastmem_failure = false;
        }
        if (!Settings::values.cpuopt_ignore_memory_aborts) {
            config.check_halt_on_memory_access = true;
        }
        break;
    // Unsafe optimizations
    case Settings::CpuAccuracy::Unsafe:
        config.unsafe_optimizations = true;
        if (!Settings::values.cpuopt_unsafe_host_mmu) {
            config.fastmem_pointer = std::nullopt;
            config.fastmem_exclusive_access = false;
        }
        if (Settings::values.cpuopt_unsafe_unfuse_fma) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        }
        if (Settings::values.cpuopt_unsafe_reduce_fp_error) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP;
        }
        if (Settings::values.cpuopt_unsafe_inaccurate_nan) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
        }
        if (Settings::values.cpuopt_unsafe_fastmem_check) {
            config.fastmem_address_space_bits = 64;
        }
        if (Settings::values.cpuopt_unsafe_ignore_global_monitor) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        }
        break;
    // Safe optimisations
    case Settings::CpuAccuracy::Auto:
        config.unsafe_optimizations = true;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        config.fastmem_address_space_bits = 64;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        break;
    // Paranoia mode for debugging optimizations
    case Settings::CpuAccuracy::Paranoid:
        config.unsafe_optimizations = false;
        config.optimizations = Dynarmic::no_optimizations;
        break;
    case Settings::CpuAccuracy::Accurate:
    default:
        break;
    }
    if (!Settings::IsFastmemEnabled()) {
        config.fastmem_pointer = std::nullopt;
        config.fastmem_exclusive_access = false;
    }
    // Out-of-range addresses and cross-page accesses must reach the callbacks.
    config.fastmem_address_space_bits = std::uint32_t(address_space_bits);
    m_cb->m_precise_memory_callback_pc = m_system.WantsMemoryCallbackPc();
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    if (m_system.GetUnmappedAccess().GetMode() == TraceFault::Mode::Fault) {
        config.check_halt_on_memory_access = true;
        // Callback exclusive operations release the monitor before the abort check.
        config.fastmem_exclusive_access = false;
        config.optimizations &= ~Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    }
    // Experimental isolation: force the same callback paths without enabling the recorder.
    const char* callbacks_only_env = std::getenv("EDEN_GNW_CPU_CALLBACKS_ONLY");
    const bool callbacks_only = callbacks_only_env && std::string_view{callbacks_only_env} == "1";
    const bool trace_gpu_reads = Common::GpuWriteReadTrace::Enabled();
    if (trace_gpu_reads || callbacks_only) {
        // Both shortcuts must be off: a clean page or a second VA alias otherwise bypasses
        // the callback, even with reactive flushing enabled. Do not change memory/sync policy.
        config.fastmem_pointer = std::nullopt;
        config.fastmem_exclusive_access = false;
        config.page_table = nullptr;
    }
    if (callbacks_only) {
        LOG_WARNING(Core_ARM,
                    "CPU callbacks-only isolation: fastmem/page-table/exclusive-fastmem disabled; "
                    "recorder={}, cpu_accuracy={}", trace_gpu_reads,
                    static_cast<int>(Settings::values.cpu_accuracy.GetValue()));
    }
    if (trace_gpu_reads) {
        Common::GpuWriteReadTrace::Get().Coverage(
            "\"backend\":\"A64_Dynarmic\",\"fastmem\":false,\"direct_page_table\":false,"
            "\"fastmem_exclusive\":false,\"data_widths\":[8,16,32,64,128],"
            "\"exclusive_loads\":\"same_read_callbacks\",\"pc_quality\":\"approximate_unvalidated\","
            "\"configured_fastmem\":" + std::to_string(Settings::IsFastmemEnabled()) +
            ",\"reactive_flushing\":" + std::to_string(Settings::values.use_reactive_flushing.GetValue()) +
            ",\"cpu_accuracy\":" + std::to_string(static_cast<int>(Settings::values.cpu_accuracy.GetValue())));
    }
    m_check_halt_base = config.check_halt_on_memory_access;
    if (m_cb->m_process->WatchpointChecksActive()) {
        config.check_halt_on_memory_access = true;
    }
    m_jit.emplace(config);
}

void ArmDynarmic64::SetWatchpointChecks(bool enabled) {
    m_jit->SetCheckHaltOnMemoryAccess(m_check_halt_base || enabled);
}

void ArmDynarmic64::RefreshMemoryCallbackPc() {
#ifdef ARCHITECTURE_x86_64
    const bool precise = m_system.WantsMemoryCallbackPc();
    if (precise != m_cb->m_precise_memory_callback_pc) {
        m_cb->m_precise_memory_callback_pc = precise;
        m_jit->ClearCache();
    }
#endif
}

HaltReason ArmDynarmic64::RunThread(Kernel::KThread* thread) {
    RefreshMemoryCallbackPc();
    m_running_thread_id = thread->GetThreadId();
    if (m_trace_continuation != thread) m_jit->ClearExclusiveState();
    const auto reason = ExecuteJit(false);
    m_trace_continuation = reason == HaltReason::Tracepoint ? thread : nullptr;
    return reason;
}

HaltReason ArmDynarmic64::StepTracepointThread(Kernel::KThread* thread) {
    RefreshMemoryCallbackPc();
    m_running_thread_id = thread->GetThreadId();
    // The single-step translation deliberately omits tracepoint instrumentation.
    // Retain exclusive state across both the trap and its one-instruction resume.
    if (m_trace_continuation != thread) m_jit->ClearExclusiveState();
    const auto reason = ExecuteJit(true);
    m_trace_continuation = reason == HaltReason::StepThread ? thread : nullptr;
    return reason;
}

HaltReason ArmDynarmic64::ExecuteJit(bool step) {
    const auto execute = [&] { return step ? m_jit->Step() : m_jit->Run(); };
    if (m_gate == nullptr) {
        return TranslateHaltReason(execute());
    }
    while (true) {
        while (m_gate->stalls.load(std::memory_order_acquire) != 0) {
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#endif
        }
        const Dynarmic::HaltReason hr = execute();
        if (hr != StallHalt) {
            return TranslateHaltReason(hr & ~StallHalt);
        }
    }
}

void DynarmicCallbacks64::CompileBegin() {
    StallGate* gate = m_parent.m_gate;
    if (gate == nullptr) {
        return;
    }
    gate->stalls.fetch_add(1, std::memory_order_acq_rel);
    for (std::size_t core = 0; core < Core::Hardware::NUM_CPU_CORES; ++core) {
        if (core != m_parent.m_core_index) {
            if (auto* arm = m_process->GetArmInterface(core)) {
                arm->RequestStallHalt();
            }
        }
    }
}

void DynarmicCallbacks64::CompileEnd() {
    if (StallGate* gate = m_parent.m_gate) {
        gate->stalls.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void ArmDynarmic64::RequestStallHalt() {
    if (m_gate != nullptr) {
        m_jit->HaltExecution(StallHalt);
    }
}

HaltReason ArmDynarmic64::StepThread(Kernel::KThread* thread) {
    RefreshMemoryCallbackPc();
    m_running_thread_id = thread->GetThreadId();
    m_trace_continuation = nullptr;
    m_jit->ClearExclusiveState();
    return ExecuteJit(true);
}

u32 ArmDynarmic64::GetSvcNumber() const {
    return m_svc;
}

void ArmDynarmic64::GetSvcArguments(std::span<uint64_t, 8> args) const {
    Dynarmic::A64::Jit const& j = *m_jit;
    for (size_t i = 0; i < 8; i++)
        args[i] = j.GetRegister(i);
}

void ArmDynarmic64::SetSvcArguments(std::span<const uint64_t, 8> args) {
    Dynarmic::A64::Jit& j = *m_jit;
    for (size_t i = 0; i < 8; i++)
        j.SetRegister(i, args[i]);
}

void ArmDynarmic64::ClearSvcScratchRegisters() {
    Dynarmic::A64::Jit& j = *m_jit;
    for (size_t i = 8; i <= 17; i++)
        j.SetRegister(i, 0);
}

const Kernel::DebugWatchpoint* ArmDynarmic64::HaltedWatchpoint() const {
    return m_halted_watchpoint;
}

void ArmDynarmic64::RewindBreakpointInstruction() {
    this->SetContext(m_breakpoint_context);
}

ArmDynarmic64::ArmDynarmic64(System& system, bool uses_wall_clock, Kernel::KProcess* process, DynarmicExclusiveMonitor& exclusive_monitor, std::size_t core_index)
    : ArmInterface{uses_wall_clock}, m_system{system}, m_exclusive_monitor{exclusive_monitor}
    , m_cb(std::make_optional<DynarmicCallbacks64>(*this, process))
    , m_core_index{core_index}
{
    if (uses_wall_clock && process->IsApplication()) {
        m_gate = &process->GetStallGate();
    }
    auto& page_table = process->GetPageTable().GetBasePageTable();
    auto& page_table_impl = page_table.GetImpl();
    MakeJit(&page_table_impl, page_table.GetAddressSpaceWidth());
}

ArmDynarmic64::~ArmDynarmic64() = default;

void ArmDynarmic64::SetTpidrroEl0(u64 value) {
    m_cb->m_tpidrro_el0 = value;
}

void ArmDynarmic64::GetContext(Kernel::Svc::ThreadContext& ctx) const {
    Dynarmic::A64::Jit const& j = *m_jit;
    auto gpr = j.GetRegisters();
    auto fpr = j.GetVectors();
    // TODO: this is inconvenient
    for (size_t i = 0; i < 29; i++)
        ctx.r[i] = gpr[i];
    ctx.fp = gpr[29];
    ctx.lr = gpr[30];
    ctx.sp = j.GetSP();
    ctx.pc = j.GetPC();
    ctx.pstate = j.GetPstate();
    ctx.v = fpr;
    ctx.fpcr = j.GetFpcr();
    ctx.fpsr = j.GetFpsr();
    ctx.tpidr = m_cb->m_tpidr_el0;
}

void ArmDynarmic64::SetContext(const Kernel::Svc::ThreadContext& ctx) {
    Dynarmic::A64::Jit& j = *m_jit;
    // TODO: this is inconvenient
    std::array<u64, 31> gpr;
    for (size_t i = 0; i < 29; i++)
        gpr[i] = ctx.r[i];
    gpr[29] = ctx.fp;
    gpr[30] = ctx.lr;
    j.SetRegisters(gpr);
    j.SetSP(ctx.sp);
    j.SetPC(ctx.pc);
    j.SetPstate(ctx.pstate);
    j.SetVectors(ctx.v);
    j.SetFpcr(ctx.fpcr);
    j.SetFpsr(ctx.fpsr);
    m_cb->m_tpidr_el0 = ctx.tpidr;
}

void ArmDynarmic64::SignalInterrupt(Kernel::KThread* thread) {
    m_jit->HaltExecution(BreakLoop);
}

void ArmDynarmic64::ClearInstructionCache() {
    m_cb->last_code_addr = u64(-1);
    m_jit->ClearCache();
}

void ArmDynarmic64::InvalidateCacheRange(u64 addr, std::size_t size) {
    m_cb->last_code_addr = u64(-1);
    m_jit->InvalidateCacheRange(addr, size);
}

} // namespace Core
