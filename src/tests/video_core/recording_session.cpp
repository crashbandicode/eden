// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "recording_test_util.h"
#include "video_core/recording/frame_overlay.h"
#include "video_core/recording/session.h"
#include "video_core/recording/session_target.h"

using namespace VideoCore::Recording;
using namespace RecordingTest;
using namespace std::chrono_literals;

namespace {
struct FakeState {
    std::mutex mutex;
    std::condition_variable cv;
    bool blocked{};
    bool entered{};
    bool fail_open{};
    std::chrono::milliseconds open_delay{};
    int fail_frame{};
    int calls{};
    std::vector<u8> means;
    std::vector<s64> timestamps;
    std::thread::id open_thread;
};
class FakeEncoder final : public H264Encoder {
public:
    FakeEncoder(std::string name_, std::shared_ptr<FakeState> state_)
        : name(std::move(name_)), state(std::move(state_)) {}
    std::string Name() const override {
        return name;
    }
    bool IsHardware() const override {
        return false;
    }
    bool Open(const EncoderConfig& config, std::string& error) override {
        std::this_thread::sleep_for(state->open_delay);
        std::lock_guard lock(state->mutex);
        state->open_thread = std::this_thread::get_id();
        width = config.width;
        height = config.height;
        if (state->fail_open) {
            error = name + " open failed";
            return false;
        }
        return true;
    }
    bool Encode(const Nv12Frame& frame, s64 pts, const PacketSink& sink,
                std::string& error) override {
        std::unique_lock lock(state->mutex);
        state->entered = true;
        state->cv.notify_all();
        if (!state->cv.wait_for(lock, 5s, [&] { return !state->blocked; })) {
            error = "fake gate timed out";
            return false;
        }
        ++state->calls;
        if (state->fail_frame == state->calls) {
            error = "fake encode failed";
            return false;
        }
        u64 sum = 0;
        for (u32 row = 0; row < height; ++row) {
            for (u32 col = 0; col < width; ++col) {
                sum += frame.y[static_cast<std::size_t>(row) * frame.y_stride + col];
            }
        }
        state->means.push_back(static_cast<u8>(sum / (static_cast<u64>(width) * height)));
        state->timestamps.push_back(pts);
        const bool key = (state->calls - 1) % 30 == 0;
        const auto unit = AccessUnit(state->calls - 1, key, key);
        lock.unlock();
        return sink(Packet{unit, pts, key});
    }
    bool Finish(const PacketSink&, std::string&) override {
        return true;
    }

private:
    std::string name;
    std::shared_ptr<FakeState> state;
    u32 width{};
    u32 height{};
};
struct GateRelease {
    std::shared_ptr<FakeState> state;
    ~GateRelease() {
        std::lock_guard lock(state->mutex);
        state->blocked = false;
        state->cv.notify_all();
    }
};
struct Buffers {
    std::array<std::vector<u8>, Session::SLOT_COUNT> slots;
    Buffers() {
        for (auto& slot : slots) {
            slot.resize(64 * 48 * 4);
        }
    }
    void Fill(u32 slot, u8 grey) {
        auto& data = slots.at(slot);
        for (std::size_t i = 0; i < data.size(); i += 4) {
            data[i] = grey;
            data[i + 1] = grey;
            data[i + 2] = grey;
            data[i + 3] = 255;
        }
    }
    FrameView View(u32 slot) const {
        return {slots.at(slot).data(), 64 * 4, false};
    }
};
std::vector<std::unique_ptr<H264Encoder>> Candidates(std::shared_ptr<FakeState> state,
                                                     std::string name = "fake") {
    std::vector<std::unique_ptr<H264Encoder>> out;
    out.push_back(std::make_unique<FakeEncoder>(std::move(name), std::move(state)));
    return out;
}
bool WaitUntil(const std::function<bool()>& condition, std::chrono::milliseconds timeout = 2000ms) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return condition();
}
void Submit(const std::shared_ptr<Session>& session, Buffers& buffers, u32 slot, u64 ticket,
            u8 grey, u32 source_width = 64, u32 source_height = 48) {
    buffers.Fill(slot, grey);
    session->SubmitFrame(slot, ticket, source_width, source_height);
    session->CompleteFrames([](u64) { return true; },
                            [&](u32 index) { return buffers.View(index); });
}
void Release(const std::shared_ptr<FakeState>& state) {
    std::lock_guard lock(state->mutex);
    state->blocked = false;
    state->cv.notify_all();
}
} // namespace

TEST_CASE("Session reports the source picture size", "[recording][session]") {
    TempDir dir;
    auto state = std::make_shared<FakeState>();
    Buffers buffers;
    std::string error;
    auto session =
        Session::Create({dir.path / "take.mp4", 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    auto stats = session->Stats();
    CHECK(stats.source_width == 0);
    CHECK(stats.source_height == 0);

    const auto slot = session->BeginFrameAt(0);
    REQUIRE(slot);
    Submit(session, buffers, *slot, 0, 128, 1280, 720);
    stats = session->Stats();
    CHECK(stats.source_width == 1280);
    CHECK(stats.source_height == 720);

    const auto second = session->BeginFrameAt(16667);
    REQUIRE(second);
    session->SubmitFrame(*second, 1, 1920, 1080);
    CHECK(session->Stats().source_width == 1280);
    CHECK(session->Stats().source_height == 720);
    session->CompleteFrames([](u64) { return true; },
                            [&](u32 index) { return buffers.View(index); });
    stats = session->Stats();
    CHECK(stats.source_width == 1920);
    CHECK(stats.source_height == 1080);
    REQUIRE(StopBounded(session, 100000));
    stats = session->Stats();
    CHECK(stats.state == SessionStats::State::Finished);
    CHECK(stats.source_width == 1920);
    CHECK(stats.source_height == 1080);
}

static void SoftwareKeyboardOverlayPositionAndScale() {
    constexpr u32 frame_width = 8;
    constexpr u32 frame_height = 8;
    constexpr u32 frame_stride = frame_width * 4;
    std::vector<u8> frame(frame_stride * frame_height);
    for (std::size_t offset = 0; offset < frame.size(); offset += 4) {
        frame[offset] = 20;     // B
        frame[offset + 1] = 40; // G
        frame[offset + 2] = 60; // R
        frame[offset + 3] = 255;
    }
    FrameOverlay overlay{
        .rgba = {200, 100, 50, 128},
        .width = 1,
        .height = 1,
        .stride = 4,
        .x = 1,
        .y = 1,
        .rect_width = 2,
        .rect_height = 2,
        .viewport_width = 4,
        .viewport_height = 4,
    };

    REQUIRE(CompositeOverlay(frame.data(), frame_width, frame_height, frame_stride, false, &overlay));

    const auto pixel = [&](u32 x, u32 y, u32 channel) {
        return frame[static_cast<std::size_t>(y) * frame_stride + x * 4 + channel];
    };
    CHECK(pixel(1, 2, 0) == 20);
    CHECK(pixel(2, 2, 0) == 35);
    CHECK(pixel(2, 2, 1) == 70);
    CHECK(pixel(2, 2, 2) == 130);
    CHECK(pixel(5, 6, 0) == 20);
    CHECK(pixel(6, 2, 2) == 60);
}

TEST_CASE("Software keyboard overlay is positioned and scaled into the recorded frame",
          "[recording][overlay]") {
    SoftwareKeyboardOverlayPositionAndScale();
}

static void SoftwareKeyboardOverlayRespectsFrameOrientation() {
    constexpr u32 frame_width = 2;
    constexpr u32 frame_height = 2;
    constexpr u32 frame_stride = frame_width * 4;
    std::vector<u8> frame(frame_stride * frame_height, 20);
    FrameOverlay overlay{
        .rgba = {255, 255, 255, 255},
        .width = 1,
        .height = 1,
        .stride = 4,
        .x = 0,
        .y = 0,
        .rect_width = 1,
        .rect_height = 1,
        .viewport_width = 2,
        .viewport_height = 2,
    };

    REQUIRE(CompositeOverlay(frame.data(), frame_width, frame_height, frame_stride, true, &overlay));

    CHECK(frame[0] == 20);
    CHECK(frame[frame_stride] == 255);
}

TEST_CASE("Software keyboard overlay follows the source frame orientation", "[recording][overlay]") {
    SoftwareKeyboardOverlayRespectsFrameOrientation();
}

static void NoKeyboardFrameByteIdentity() {
    constexpr u32 frame_width = 4;
    constexpr u32 frame_height = 3;
    constexpr u32 frame_stride = frame_width * 4;
    std::vector<u8> frame(frame_stride * frame_height);
    for (std::size_t i = 0; i < frame.size(); ++i) {
        frame[i] = static_cast<u8>((i * 31) & 0xff);
    }
    const auto original = frame;

    CHECK_FALSE(CompositeOverlay(frame.data(), frame_width, frame_height, frame_stride, false,
                                 nullptr));
    CHECK(frame == original);
}

TEST_CASE("No software keyboard leaves captured frame byte-identical", "[recording][overlay]") {
    NoKeyboardFrameByteIdentity();
}

static void SessionSnapshotsKeyboardOverlayAtSubmit() {
    TempDir dir;
    auto state = std::make_shared<FakeState>();
    Buffers buffers;
    std::string error;
    auto session =
        Session::Create({dir.path / "take.mp4", 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);

    auto overlay = std::make_shared<FrameOverlay>(FrameOverlay{
        .rgba = {255, 255, 255, 255},
        .width = 1,
        .height = 1,
        .stride = 4,
        .x = 0,
        .y = 0,
        .rect_width = 64,
        .rect_height = 48,
        .viewport_width = 64,
        .viewport_height = 48,
    });
    session->SetOverlay(overlay);
    const auto slot = session->BeginFrameAt(0);
    REQUIRE(slot);
    buffers.Fill(*slot, 100);
    session->SubmitFrame(*slot, 0, 64, 48);
    session->SetOverlay(nullptr);
    session->CompleteFrames([](u64) { return true; },
                            [&](u32 index) { return buffers.View(index); });

    REQUIRE(WaitUntil([&] { return session->Stats().frames == 1; }));
    REQUIRE(StopBounded(session, 100000));
    std::lock_guard lock(state->mutex);
    REQUIRE(state->means.size() == 1);
    CHECK(state->means.front() > 200);
}

TEST_CASE("Session snapshots the keyboard overlay when a frame is submitted",
          "[recording][overlay][session]") {
    SessionSnapshotsKeyboardOverlayAtSubmit();
}

TEST_CASE("Session retains the source picture size after encoder error", "[recording][session]") {
    TempDir dir;
    auto state = std::make_shared<FakeState>();
    state->fail_frame = 1;
    Buffers buffers;
    std::string error;
    auto session =
        Session::Create({dir.path / "take.mp4", 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    const auto slot = session->BeginFrameAt(0);
    REQUIRE(slot);
    Submit(session, buffers, *slot, 0, 128, 1280, 720);
    REQUIRE(WaitUntil([&] { return session->Stats().state == SessionStats::State::Error; }));
    REQUIRE(StopBounded(session, 100000));
    const auto stats = session->Stats();
    CHECK(stats.state == SessionStats::State::Error);
    CHECK(stats.source_width == 1280);
    CHECK(stats.source_height == 720);
}

TEST_CASE("Session clock starts after encoder opens", "[recording][session]") {
    TempDir dir;
    auto state = std::make_shared<FakeState>();
    state->open_delay = 300ms;
    Buffers buffers;
    std::string error;
    auto session =
        Session::Create({dir.path / "take.mp4", 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    CHECK(session->Stats().elapsed_us < 100000);

    const auto slot = session->BeginFrame();
    REQUIRE(slot);
    Submit(session, buffers, *slot, 0, 128);
    REQUIRE(WaitUntil([&] { return session->Stats().frames == 1 || !session->WantsFrames(); }));
    REQUIRE(StopBounded(session, 100000));
    std::lock_guard lock(state->mutex);
    REQUIRE(state->timestamps.size() == 1);
    CHECK(state->timestamps.front() >= 0);
    CHECK(state->timestamps.front() < 100000);
}

TEST_CASE("Session preserves frame mapping and timing", "[recording][session]") {
    TempDir dir;
    const auto path = dir.path / "take.mp4";
    auto state = std::make_shared<FakeState>();
    Buffers buffers;
    std::string error;
    const auto caller = std::this_thread::get_id();
    auto session = Session::Create({path, 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    CHECK(session->Width() == 64);
    CHECK(session->Height() == 48);
    for (int i = 0; i < 120; ++i) {
        const auto slot = session->BeginFrameAt(static_cast<s64>(i) * 1000000 / 60);
        REQUIRE(slot);
        REQUIRE(*slot < Session::SLOT_COUNT);
        Submit(session, buffers, *slot, static_cast<u64>(i), static_cast<u8>(i));
        REQUIRE(WaitUntil([&] {
            return session->Stats().frames >= static_cast<u64>(i + 1) || !session->WantsFrames();
        }));
        REQUIRE(session->WantsFrames());
    }
    REQUIRE(StopBounded(session, 2000000));
    const auto stats = session->Stats();
    CHECK(stats.state == SessionStats::State::Finished);
    CHECK(stats.frames == 120);
    CHECK(stats.dropped_frames == 0);
    CHECK(stats.encoder == "fake");
    REQUIRE(std::filesystem::exists(path));
    const auto data = ReadFile(path);
    CHECK(SampleCount(data) == 120);
    CHECK(MediaDuration(data) == 180000);
    std::lock_guard lock(state->mutex);
    CHECK(state->open_thread != caller);
    REQUIRE(state->means.size() == 120);
    REQUIRE(state->timestamps.size() == 120);
    for (int i = 0; i < 120; ++i) {
        CHECK(state->means[static_cast<std::size_t>(i)] == 16 + (220 * i + 128) / 256);
        CHECK(state->timestamps[static_cast<std::size_t>(i)] == static_cast<s64>(i) * 1000000 / 60);
    }
}

TEST_CASE("A late first picture does not shorten the take", "[recording][session]") {
    TempDir dir;
    const auto path = dir.path / "late.mp4";
    auto state = std::make_shared<FakeState>();
    Buffers buffers;
    std::string error;
    auto session = Session::Create({path, 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    for (s64 t : {100000, 250000}) {
        auto slot = session->BeginFrameAt(t);
        REQUIRE(slot);
        Submit(session, buffers, *slot, t, 100);
    }
    REQUIRE(StopBounded(session, 300000));
    auto data = ReadFile(path);
    REQUIRE(MediaDuration(data) == 27000);
    const auto stts = Child(data, Stbl(data, Child(data, {"root", 0, 0, data.size()}, "moov")), "stts");
    CHECK(U32(data, stts.payload + 12) == 22500); // second picture still begins at 250 ms
}

TEST_CASE("An old recorder cannot publish to a stopped or rebooted renderer", "[recording][session]") {
    TempDir dir;
    auto state = std::make_shared<FakeState>();
    std::string error;
    auto session = Session::Create({dir.path / "take.mp4", 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    auto first = std::make_shared<SessionTarget>();
    std::weak_ptr<SessionTarget> old = first;
    REQUIRE(PublishSession(old, session));
    CHECK(first->load() == session);
    first.reset(); // emulation exits while the GUI still owns the recorder
    auto reboot = std::make_shared<SessionTarget>();
    REQUIRE(PublishSession(reboot, session));
    CHECK_FALSE(PublishSession(old, session)); // late encoder open
    CHECK_FALSE(PublishSession(old, nullptr)); // late Stop
    CHECK(reboot->load() == session);
    CHECK(PublishSession(reboot, nullptr));
    CHECK_FALSE(reboot->load());
}

TEST_CASE("Session selects encoders in order on its worker thread", "[recording][session]") {
    TempDir dir;
    auto first = std::make_shared<FakeState>();
    first->fail_open = true;
    auto second = std::make_shared<FakeState>();
    std::vector<std::unique_ptr<H264Encoder>> candidates;
    candidates.push_back(std::make_unique<FakeEncoder>("first", first));
    candidates.push_back(std::make_unique<FakeEncoder>("second", second));
    std::string error;
    const auto caller = std::this_thread::get_id();
    auto session =
        Session::Create({dir.path / "take.mp4", 64, 48, 60, 1000}, std::move(candidates), error);
    REQUIRE(session);
    CHECK(session->Stats().encoder == "second");
    {
        std::lock_guard lock1(first->mutex);
        std::lock_guard lock2(second->mutex);
        CHECK(first->open_thread != caller);
        CHECK(second->open_thread == first->open_thread);
    }
    REQUIRE(StopBounded(session, 100000));
}

TEST_CASE("Session reports all encoder open failures", "[recording][session]") {
    TempDir dir;
    const auto path = dir.path / "take.mp4";
    auto first = std::make_shared<FakeState>();
    auto second = std::make_shared<FakeState>();
    first->fail_open = true;
    second->fail_open = true;
    std::vector<std::unique_ptr<H264Encoder>> candidates;
    candidates.push_back(std::make_unique<FakeEncoder>("first", first));
    candidates.push_back(std::make_unique<FakeEncoder>("second", second));
    std::string error;
    const auto session = Session::Create({path, 64, 48, 60, 1000}, std::move(candidates), error);
    REQUIRE_FALSE(session);
    CHECK(error.find("first") != std::string::npos);
    CHECK(error.find("second") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK_FALSE(std::filesystem::exists(Part(path)));
}

TEST_CASE("Session drops under backpressure without blocking the render thread",
          "[recording][session]") {
    TempDir dir;
    const auto path = dir.path / "take.mp4";
    auto state = std::make_shared<FakeState>();
    state->blocked = true;
    Buffers buffers;
    std::string error;
    auto session = Session::Create({path, 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    GateRelease release{state};
    const auto first = session->BeginFrameAt(0);
    REQUIRE(first);
    REQUIRE(*first < Session::SLOT_COUNT);
    Submit(session, buffers, *first, 0, 0);
    REQUIRE(WaitUntil([&] {
        std::lock_guard lock(state->mutex);
        return state->entered;
    }));
    for (int i = 1; i < 30; ++i) {
        const auto start = std::chrono::steady_clock::now();
        const auto slot = session->BeginFrameAt(static_cast<s64>(i) * 1000000 / 60);
        CHECK(std::chrono::steady_clock::now() - start < 50ms);
        if (i <= static_cast<int>(Session::SLOT_COUNT)) {
            REQUIRE(slot);
        }
        if (slot) {
            REQUIRE(*slot < Session::SLOT_COUNT);
            Submit(session, buffers, *slot, static_cast<u64>(i), static_cast<u8>(i));
        }
    }
    CHECK(session->Stats().dropped_frames > 0);
    Release(state);
    REQUIRE(StopBounded(session, 500000));
    const auto stats = session->Stats();
    CHECK(stats.state == SessionStats::State::Finished);
    CHECK(stats.frames + stats.dropped_frames == 30);
    REQUIRE(std::filesystem::exists(path));
    CHECK(SampleCount(ReadFile(path)) == stats.frames);
}

TEST_CASE("Session completes submitted slots oldest first", "[recording][session]") {
    TempDir dir;
    Buffers buffers;
    auto state = std::make_shared<FakeState>();
    std::string error;
    auto session =
        Session::Create({dir.path / "take.mp4", 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    std::vector<u32> slots;
    for (u32 i = 0; i < 3; ++i) {
        auto slot = session->BeginFrameAt(static_cast<s64>(i) * 1000000 / 60);
        REQUIRE(slot);
        REQUIRE(*slot < Session::SLOT_COUNT);
        buffers.Fill(*slot, static_cast<u8>(i));
        slots.push_back(*slot);
        session->SubmitFrame(*slot, i + 1, 64, 48);
    }
    CHECK(session->PendingFrames() == 3);
    std::vector<u64> checked;
    std::vector<u32> completed;
    session->CompleteFrames(
        [&](u64 ticket) {
            checked.push_back(ticket);
            return ticket != 1;
        },
        [&](u32 slot) {
            completed.push_back(slot);
            return buffers.View(slot);
        });
    CHECK(session->PendingFrames() == 3);
    CHECK(completed.empty());
    REQUIRE(checked.size() == 1);
    CHECK(checked[0] == 1);
    session->CompleteFrames([](u64) { return true; },
                            [&](u32 slot) {
                                completed.push_back(slot);
                                return buffers.View(slot);
                            });
    CHECK(completed == slots);
    CHECK(session->PendingFrames() == 0);
    REQUIRE(StopBounded(session, 100000));
}

TEST_CASE("Session cancels the file on encoder failure", "[recording][session]") {
    TempDir dir;
    const auto path = dir.path / "take.mp4";
    Buffers buffers;
    auto state = std::make_shared<FakeState>();
    state->fail_frame = 10;
    std::string error;
    auto session = Session::Create({path, 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    for (int i = 0; i < 10; ++i) {
        const auto slot = session->BeginFrameAt(static_cast<s64>(i) * 1000000 / 60);
        REQUIRE(slot);
        REQUIRE(*slot < Session::SLOT_COUNT);
        Submit(session, buffers, *slot, static_cast<u64>(i), static_cast<u8>(i));
        REQUIRE(WaitUntil([&] {
            return session->Stats().frames >= static_cast<u64>(i + 1) || !session->WantsFrames();
        }));
    }
    REQUIRE(WaitUntil([&] { return session->Stats().state == SessionStats::State::Error; }));
    CHECK_FALSE(session->Stats().error.empty());
    CHECK_FALSE(session->WantsFrames());
    REQUIRE(StopBounded(session, 200000));
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK_FALSE(std::filesystem::exists(Part(path)));
}

TEST_CASE("Session abandons unfinished GPU tickets on stop", "[recording][session]") {
    TempDir dir;
    const auto path = dir.path / "take.mp4";
    Buffers buffers;
    auto state = std::make_shared<FakeState>();
    std::string error;
    auto session = Session::Create({path, 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    auto first = session->BeginFrameAt(0);
    REQUIRE(first);
    REQUIRE(*first < Session::SLOT_COUNT);
    Submit(session, buffers, *first, 1, 20, 32, 24);
    REQUIRE(WaitUntil([&] { return session->Stats().frames == 1; }));
    for (int i = 1; i <= 2; ++i) {
        auto slot = session->BeginFrameAt(static_cast<s64>(i) * 1000000 / 60);
        REQUIRE(slot);
        session->SubmitFrame(*slot, static_cast<u64>(i + 1), 64, 48);
    }
    REQUIRE(session->PendingFrames() == 2);
    REQUIRE(StopBounded(session, 100000, 1000ms));
    CHECK(session->Stats().dropped_frames == 2);
    CHECK(session->Stats().state == SessionStats::State::Finished);
    REQUIRE(std::filesystem::exists(path));
    CHECK(SampleCount(ReadFile(path)) == 1);
    // The only picture in the file was enlarged. The later full-size copies never completed.
    CHECK(session->Stats().source_width == 32);
    CHECK(session->Stats().source_height == 24);
}

TEST_CASE("Renderer detach waits for queued slot ownership", "[recording][session]") {
    TempDir dir;
    Buffers buffers;
    auto state = std::make_shared<FakeState>();
    state->blocked = true;
    std::string error;
    auto session =
        Session::Create({dir.path / "take.mp4", 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    GateRelease release{state};
    auto first = session->BeginFrameAt(0);
    REQUIRE(first);
    REQUIRE(*first < Session::SLOT_COUNT);
    Submit(session, buffers, *first, 1, 10);
    REQUIRE(WaitUntil([&] {
        std::lock_guard lock(state->mutex);
        return state->entered;
    }));
    auto second = session->BeginFrameAt(16667);
    REQUIRE(second);
    REQUIRE(*second < Session::SLOT_COUNT);
    Submit(session, buffers, *second, 2, 20);
    // During normal presentation, teardown must defer, not wait on the blocked encoder.
    CHECK_FALSE(session->TryDetachRenderer());
    auto done = std::make_shared<std::promise<void>>();
    auto result = done->get_future();
    std::thread([session, done] {
        session->DetachRenderer();
        done->set_value();
    }).detach();
    if (result.wait_for(100ms) == std::future_status::ready) {
        for (u32 slot = 0; slot < Session::SLOT_COUNT; ++slot) {
            buffers.Fill(slot, 255);
        }
    }
    Release(state);
    REQUIRE(result.wait_for(2000ms) == std::future_status::ready);
    CHECK_FALSE(session->BeginFrameAt(33333));
    for (u32 slot = 0; slot < Session::SLOT_COUNT; ++slot) {
        buffers.Fill(slot, 255);
    }
    REQUIRE(StopBounded(session, 100000));
    std::lock_guard lock(state->mutex);
    REQUIRE_FALSE(state->means.empty());
    CHECK(state->means[0] == 16 + (220 * 10 + 128) / 256);
    if (state->means.size() > 1) {
        CHECK(state->means[1] == 16 + (220 * 20 + 128) / 256);
    }
}

namespace {
class OutputPatternEncoder final : public H264Encoder {
public:
    explicit OutputPatternEncoder(bool latency_) : latency(latency_) {}
    std::string Name() const override {
        return latency ? "latency" : "double";
    }
    bool IsHardware() const override {
        return false;
    }
    bool Open(const EncoderConfig&, std::string&) override {
        return true;
    }
    bool Encode(const Nv12Frame&, s64 pts, const PacketSink& sink, std::string&) override {
        if (latency) {
            pending.push_back(pts);
            if (pending.size() > 2) {
                return Emit(pending.size() - 3, pending[pending.size() - 3], sink);
            }
            return true;
        }
        return Emit(0, pts, sink) && Emit(1, pts + 8333, sink);
    }
    bool Finish(const PacketSink& sink, std::string&) override {
        if (!latency) {
            return true;
        }
        const std::size_t start = pending.size() > 2 ? pending.size() - 2 : 0;
        for (std::size_t i = start; i < pending.size(); ++i) {
            if (!Emit(i, pending[i], sink)) {
                return false;
            }
        }
        return true;
    }

private:
    static bool Emit(std::size_t index, s64 pts, const PacketSink& sink) {
        const auto unit = AccessUnit(static_cast<int>(index), index == 0, index == 0);
        return sink(Packet{unit, pts, index == 0});
    }
    bool latency;
    std::vector<s64> pending;
};
std::vector<std::unique_ptr<H264Encoder>> PatternCandidates(bool latency) {
    std::vector<std::unique_ptr<H264Encoder>> out;
    out.push_back(std::make_unique<OutputPatternEncoder>(latency));
    return out;
}
} // namespace

TEST_CASE("Session cancellation returns an acquired slot without a drop", "[recording][session]") {
    TempDir dir;
    auto state = std::make_shared<FakeState>();
    std::string error;
    auto session =
        Session::Create({dir.path / "cancel.mp4", 64, 48, 60, 1000}, Candidates(state), error);
    REQUIRE(session);
    std::vector<u32> slots;
    for (u32 i = 0; i < Session::SLOT_COUNT; ++i) {
        auto slot = session->BeginFrameAt(static_cast<s64>(i) * 1000000 / 60);
        REQUIRE(slot);
        slots.push_back(*slot);
    }
    session->CancelFrame(slots[2]);
    const auto replacement =
        session->BeginFrameAt(static_cast<s64>(Session::SLOT_COUNT) * 1000000 / 60);
    REQUIRE(replacement);
    CHECK(*replacement == slots[2]);
    CHECK(session->Stats().dropped_frames == 0);
    for (u32 slot : slots) {
        session->CancelFrame(slot);
    }
    REQUIRE(StopBounded(session, 200000));
}

TEST_CASE("Session drains delayed packets with their input timestamps", "[recording][session]") {
    TempDir dir;
    const auto path = dir.path / "latency.mp4";
    Buffers buffers;
    std::string error;
    auto session = Session::Create({path, 64, 48, 30, 1000}, PatternCandidates(true), error);
    REQUIRE(session);
    for (int i = 0; i < 3; ++i) {
        const auto slot = session->BeginFrameAt(static_cast<s64>(i) * 1000000 / 30);
        REQUIRE(slot);
        REQUIRE(*slot < Session::SLOT_COUNT);
        Submit(session, buffers, *slot, static_cast<u64>(i), static_cast<u8>(i));
    }
    REQUIRE(StopBounded(session, 100000));
    CHECK(session->Stats().state == SessionStats::State::Finished);
    CHECK(session->Stats().frames == 3);
    REQUIRE(std::filesystem::exists(path));
    const auto data = ReadFile(path);
    CHECK(SampleCount(data) == 3);
    CHECK(MediaDuration(data) == 9000);
    const Box root{"root", 0, 0, data.size()};
    const auto stts = Child(data, Stbl(data, Child(data, root, "moov")), "stts");
    REQUIRE(U32(data, stts.payload + 4) == 1);
    CHECK(U32(data, stts.payload + 8) == 3);
    CHECK(U32(data, stts.payload + 12) == 3000);
}

TEST_CASE("Session writes every packet emitted by one Encode", "[recording][session]") {
    TempDir dir;
    const auto path = dir.path / "double.mp4";
    Buffers buffers;
    std::string error;
    auto session = Session::Create({path, 64, 48, 60, 1000}, PatternCandidates(false), error);
    REQUIRE(session);
    const auto slot = session->BeginFrameAt(0);
    REQUIRE(slot);
    REQUIRE(*slot < Session::SLOT_COUNT);
    Submit(session, buffers, *slot, 0, 40);
    REQUIRE(StopBounded(session, 33333));
    CHECK(session->Stats().state == SessionStats::State::Finished);
    CHECK(session->Stats().frames == 2);
    REQUIRE(std::filesystem::exists(path));
    const auto data = ReadFile(path);
    CHECK(SampleCount(data) == 2);
    CHECK(MediaDuration(data) == 3000);
}
