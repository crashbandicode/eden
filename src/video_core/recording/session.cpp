// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <utility>

#include "video_core/recording/frame_pacer.h"
#include "video_core/recording/mp4_writer.h"
#include "video_core/recording/nv12.h"
#include "video_core/recording/session.h"
#include "video_core/recording/session_target.h"

namespace VideoCore::Recording {
using Clock = std::chrono::steady_clock;

struct Session::Impl {
    enum class SlotState { Free, Acquired, Submitted, Queued };
    struct Slot {
        SlotState state{SlotState::Free};
        u64 ticket{};
        u32 source_width{}, source_height{};
        s64 pts{};
        FrameView view{};
        std::shared_ptr<const FrameOverlay> overlay;
    };
    explicit Impl(const SessionConfig& config_)
        : config(config_), pacer(config.fps), start(Clock::now()) {
        stats.state = SessionStats::State::Recording;
    }
    SessionConfig config;
    FramePacer pacer;
    Clock::time_point start;
    mutable std::mutex mutex;
    std::mutex join_mutex;
    std::condition_variable cv;
    std::thread worker;
    std::array<Slot, SLOT_COUNT> slots;
    std::deque<u32> pending;
    std::deque<u32> queue;
    SessionStats stats;
    AtomicSharedPtr<const FrameOverlay> overlay;
    std::atomic<bool> overlay_active{};
    bool accepting{true};
    bool attached{true};
    bool stop_started{};
    bool draining{};
    bool worker_done{true};
    s64 end_us{};

    s64 Now() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    }
    void DiscardLocked() {
        for (auto& slot : slots) {
            if (slot.state != SlotState::Free) {
                ++stats.dropped_frames;
                slot.state = SlotState::Free;
            }
            slot.overlay.reset();
        }
        pending.clear();
        queue.clear();
    }
    void FailLocked(std::string message) {
        accepting = false;
        attached = false;
        stats.state = SessionStats::State::Error;
        stats.error = message.empty() ? "recording failed" : std::move(message);
        if (!stop_started) {
            stats.elapsed_us = Now();
        }
        DiscardLocked();
        worker_done = true;
        cv.notify_all();
    }
    void Join() {
        std::lock_guard lock(join_mutex);
        if (worker.joinable()) {
            worker.join();
        }
    }
    void Run(std::vector<std::unique_ptr<H264Encoder>> candidates,
             std::promise<std::pair<bool, std::string>> ready) {
        Mp4Writer writer;
        std::unique_ptr<H264Encoder> encoder;
        bool notified = false;
        try {
            std::string failures;
            EncoderConfig encoder_config{config.width, config.height, config.fps,
                                         config.bitrate_kbps};
            for (auto& candidate : candidates) {
                if (!candidate) {
                    continue;
                }
                std::string error;
                if (candidate->Open(encoder_config, error)) {
                    encoder = std::move(candidate);
                    break;
                }
                if (!failures.empty()) {
                    failures += "; ";
                }
                failures += candidate->Name() + ": " + (error.empty() ? "open failed" : error);
            }
            candidates.clear();
            if (!encoder) {
                const std::string error = failures.empty() ? "no encoder candidates" : failures;
                ready.set_value({false, error});
                notified = true;
                std::lock_guard lock(mutex);
                FailLocked(error);
                return;
            }
            std::string error;
            if (!writer.Open(config.path, {config.width, config.height, 90000}, error)) {
                encoder.reset();
                ready.set_value({false, error});
                notified = true;
                std::lock_guard lock(mutex);
                FailLocked(error);
                return;
            }
            writer.SetParameterSets(encoder->ParameterSets());
            {
                std::lock_guard lock(mutex);
                stats.encoder = encoder->Name();
            }
            ready.set_value({true, {}});
            notified = true;
            const std::size_t pixels = static_cast<std::size_t>(config.width) * config.height;
            std::vector<u8> nv12(pixels + pixels / 2);
            std::vector<u8> composited;
            std::string sink_error;
            const PacketSink sink = [&](const Packet& packet) {
                // Hold the first picture from take start; keep subsequent presentation times.
                const s64 pts = writer.SampleCount() == 0 ? 0 : packet.pts_us;
                if (!writer.AddAccessUnit(packet.data, pts, packet.keyframe,
                                          sink_error)) {
                    return false;
                }
                std::lock_guard lock(mutex);
                ++stats.frames;
                cv.notify_all();
                return true;
            };
            for (;;) {
                u32 index{};
                FrameView view;
                std::shared_ptr<const FrameOverlay> frame_overlay;
                s64 pts{};
                {
                    std::unique_lock lock(mutex);
                    cv.wait(lock, [&] {
                        return !queue.empty() || draining ||
                               stats.state == SessionStats::State::Error;
                    });
                    if (stats.state == SessionStats::State::Error) {
                        break;
                    }
                    if (queue.empty()) {
                        break;
                    }
                    index = queue.front();
                    queue.pop_front();
                    view = slots[index].view;
                    frame_overlay = std::move(slots[index].overlay);
                    pts = slots[index].pts;
                }
                if (frame_overlay) {
                    const auto byte_count = static_cast<std::size_t>(view.stride) * config.height;
                    composited.resize(byte_count);
                    std::memcpy(composited.data(), view.data, byte_count);
                    if (CompositeOverlay(composited.data(), config.width, config.height,
                                         view.stride, view.bottom_up, frame_overlay.get())) {
                        view.data = composited.data();
                    } else {
                        composited.clear();
                    }
                } else if (composited.capacity() != 0) {
                    std::vector<u8>{}.swap(composited);
                }
                BgraToNv12(view.data, view.stride, view.bottom_up, config.width, config.height,
                           nv12.data(), config.width, nv12.data() + pixels, config.width);
                {
                    std::lock_guard lock(mutex);
                    slots[index].state = SlotState::Free;
                    cv.notify_all();
                }
                const Nv12Frame frame{nv12.data(), config.width, nv12.data() + pixels,
                                      config.width};
                error.clear();
                sink_error.clear();
                if (!encoder->Encode(frame, pts, sink, error)) {
                    if (!sink_error.empty()) {
                        error = sink_error;
                    } else if (error.empty()) {
                        error = "encoder failed";
                    }
                    writer.Cancel();
                    encoder.reset();
                    std::lock_guard lock(mutex);
                    FailLocked(error);
                    return;
                }
            }
            bool failed = false;
            {
                std::lock_guard lock(mutex);
                failed = stats.state == SessionStats::State::Error;
                if (failed) {
                    error = stats.error;
                }
            }
            if (failed) {
                writer.Cancel();
                encoder.reset();
                std::lock_guard lock(mutex);
                FailLocked(error);
                return;
            }
            error.clear();
            sink_error.clear();
            if (!encoder->Finish(sink, error)) {
                if (!sink_error.empty()) {
                    error = sink_error;
                } else if (error.empty()) {
                    error = "encoder drain failed";
                }
                writer.Cancel();
                encoder.reset();
                std::lock_guard lock(mutex);
                FailLocked(error);
                return;
            }
            if (!writer.Finish(end_us, error)) {
                writer.Cancel();
                encoder.reset();
                std::lock_guard lock(mutex);
                FailLocked(error);
                return;
            }
            encoder.reset();
            std::lock_guard lock(mutex);
            stats.state = SessionStats::State::Finished;
            worker_done = true;
            cv.notify_all();
        } catch (const std::exception& ex) {
            if (!notified) {
                ready.set_value({false, ex.what()});
            }
            writer.Cancel();
            encoder.reset();
            std::lock_guard lock(mutex);
            FailLocked(ex.what());
        } catch (...) {
            if (!notified) {
                ready.set_value({false, "encoder threw an exception"});
            }
            writer.Cancel();
            encoder.reset();
            std::lock_guard lock(mutex);
            FailLocked("encoder threw an exception");
        }
    }
};

Session::Session(const SessionConfig& config) : impl(std::make_unique<Impl>(config)) {}
std::shared_ptr<Session> Session::Create(const SessionConfig& config,
                                         std::vector<std::unique_ptr<H264Encoder>> candidates,
                                         std::string& error) {
    if (!config.width || !config.height || config.width > 65535 || config.height > 65535 ||
        config.width % 2 || config.height % 2 || config.fps == 0 || config.fps > 60) {
        error = "invalid session dimensions or fps";
        return nullptr;
    }
    try {
        auto session = std::shared_ptr<Session>(new Session(config));
        std::promise<std::pair<bool, std::string>> ready;
        auto result = ready.get_future();
        session->impl->worker_done = false;
        try {
            session->impl->worker = std::thread(&Impl::Run, session->impl.get(),
                                                std::move(candidates), std::move(ready));
        } catch (...) {
            session->impl->worker_done = true;
            throw;
        }
        const auto [ok, message] = result.get();
        if (!ok) {
            session->impl->Join();
            error = message;
            return nullptr;
        }
        {
            std::lock_guard lock(session->impl->mutex);
            session->impl->start = Clock::now();
            if (session->impl->stats.state == SessionStats::State::Error) {
                session->impl->stats.elapsed_us = 0;
            }
        }
        error.clear();
        return session;
    } catch (const std::exception& ex) {
        error = ex.what();
        return nullptr;
    }
}
Session::~Session() {
    Stop();
}
u32 Session::Width() const {
    return impl->config.width;
}
u32 Session::Height() const {
    return impl->config.height;
}
std::optional<u32> Session::BeginFrame() {
    return BeginFrameAt(impl->Now());
}
std::optional<u32> Session::BeginFrameAt(s64 t_us) {
    std::lock_guard lock(impl->mutex);
    if (!impl->accepting || impl->stats.state != SessionStats::State::Recording ||
        !impl->pacer.Accept(t_us)) {
        return std::nullopt;
    }
    for (u32 i = 0; i < SLOT_COUNT; ++i) {
        if (impl->slots[i].state == Impl::SlotState::Free) {
            impl->slots[i].state = Impl::SlotState::Acquired;
            impl->slots[i].pts = t_us;
            return i;
        }
    }
    ++impl->stats.dropped_frames;
    return std::nullopt;
}
void Session::SubmitFrame(u32 slot, u64 ticket, u32 source_width, u32 source_height) {
    std::lock_guard lock(impl->mutex);
    if (slot >= SLOT_COUNT || !impl->accepting ||
        impl->slots[slot].state != Impl::SlotState::Acquired) {
        return;
    }
    impl->slots[slot].state = Impl::SlotState::Submitted;
    if (impl->overlay_active.load(std::memory_order_acquire)) {
        impl->slots[slot].overlay = impl->overlay.load(std::memory_order_acquire);
    } else {
        impl->slots[slot].overlay.reset();
    }
    impl->slots[slot].ticket = ticket;
    impl->slots[slot].source_width = source_width;
    impl->slots[slot].source_height = source_height;
    impl->pending.push_back(slot);
}
void Session::SetOverlay(std::shared_ptr<const FrameOverlay> overlay) {
    if (!overlay) {
        impl->overlay_active.store(false, std::memory_order_release);
        impl->overlay.store(nullptr, std::memory_order_release);
        return;
    }
    impl->overlay.store(std::move(overlay), std::memory_order_release);
    impl->overlay_active.store(true, std::memory_order_release);
}
void Session::CancelFrame(u32 slot) {
    std::lock_guard lock(impl->mutex);
    if (slot < SLOT_COUNT && impl->slots[slot].state == Impl::SlotState::Acquired) {
        impl->slots[slot].state = Impl::SlotState::Free;
        impl->cv.notify_all();
    }
}
void Session::CompleteFrames(const std::function<bool(u64)>& is_done,
                             const std::function<FrameView(u32)>& view_of) {
    for (;;) {
        u32 slot{};
        u64 ticket{};
        {
            std::lock_guard lock(impl->mutex);
            if (!impl->attached || impl->draining || impl->pending.empty() ||
                impl->stats.state != SessionStats::State::Recording) {
                return;
            }
            slot = impl->pending.front();
            ticket = impl->slots[slot].ticket;
        }
        if (!is_done(ticket)) {
            return;
        }
        const FrameView view = view_of(slot);
        {
            std::lock_guard lock(impl->mutex);
            if (!impl->attached || impl->draining || impl->pending.empty() ||
                impl->pending.front() != slot ||
                impl->slots[slot].state != Impl::SlotState::Submitted ||
                impl->slots[slot].ticket != ticket) {
                return;
            }
            if (!view.data ||
                static_cast<u64>(view.stride) < static_cast<u64>(impl->config.width) * 4) {
                impl->stats.state = SessionStats::State::Error;
                impl->stats.error = "invalid frame view";
                impl->accepting = false;
                impl->cv.notify_all();
                return;
            }
            impl->pending.pop_front();
            impl->slots[slot].view = view;
            impl->slots[slot].state = Impl::SlotState::Queued;
            impl->stats.source_width = impl->slots[slot].source_width;
            impl->stats.source_height = impl->slots[slot].source_height;
            impl->queue.push_back(slot);
            impl->cv.notify_all();
        }
    }
}
bool Session::WantsFrames() const {
    std::lock_guard lock(impl->mutex);
    return impl->accepting && impl->stats.state == SessionStats::State::Recording;
}
u32 Session::PendingFrames() const {
    std::lock_guard lock(impl->mutex);
    return static_cast<u32>(impl->pending.size());
}
u32 Session::AvailableSlots() const {
    std::lock_guard lock(impl->mutex);
    return static_cast<u32>(
        std::count_if(impl->slots.begin(), impl->slots.end(),
                      [](const auto& slot) { return slot.state == Impl::SlotState::Free; }));
}
bool Session::TryDetachRenderer() {
    std::lock_guard lock(impl->mutex);
    if (std::any_of(impl->slots.begin(), impl->slots.end(),
                    [](const auto& slot) { return slot.state != Impl::SlotState::Free; })) {
        return false;
    }
    impl->accepting = impl->attached = false;
    return true;
}
void Session::DetachRenderer() {
    std::unique_lock lock(impl->mutex);
    impl->accepting = false;
    impl->attached = false;
    for (auto& slot : impl->slots) {
        if (slot.state == Impl::SlotState::Acquired || slot.state == Impl::SlotState::Submitted) {
            slot.state = Impl::SlotState::Free;
            slot.overlay.reset();
            ++impl->stats.dropped_frames;
        }
    }
    impl->pending.clear();
    impl->cv.notify_all();
    impl->cv.wait(lock, [&] {
        return std::none_of(impl->slots.begin(), impl->slots.end(),
                            [](const auto& slot) { return slot.state == Impl::SlotState::Queued; });
    });
}
void Session::Stop() {
    StopAt(impl->Now());
}
void Session::StopAt(s64 t_us) {
    {
        std::unique_lock lock(impl->mutex);
        if (!impl->stop_started) {
            impl->stop_started = true;
            impl->accepting = false;
            impl->end_us = std::max<s64>(0, t_us);
            impl->stats.elapsed_us = impl->end_us;
            impl->cv.wait_for(lock, std::chrono::milliseconds(250),
                              [&] { return impl->pending.empty() || impl->worker_done; });
            for (auto& slot : impl->slots) {
                if (slot.state == Impl::SlotState::Submitted ||
                    slot.state == Impl::SlotState::Acquired) {
                    slot.state = Impl::SlotState::Free;
                    ++impl->stats.dropped_frames;
                }
            }
            impl->pending.clear();
            impl->draining = true;
            impl->cv.notify_all();
        }
        impl->cv.wait(lock, [&] { return impl->worker_done; });
    }
    impl->Join();
}
SessionStats Session::Stats() const {
    std::lock_guard lock(impl->mutex);
    auto stats = impl->stats;
    if (!impl->stop_started && stats.state == SessionStats::State::Recording) {
        stats.elapsed_us = impl->Now();
    }
    return stats;
}

} // namespace VideoCore::Recording
