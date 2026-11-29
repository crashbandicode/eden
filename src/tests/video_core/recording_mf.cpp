// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <catch2/catch_test_macros.hpp>
#include <windows.h>

#include "recording_integration.h"
#include "recording_test_util.h"
#include "video_core/recording/h264_encoder_mf.h"
#include "video_core/recording/nv12.h"
#include "video_core/recording/session.h"

using namespace VideoCore::Recording;
using namespace RecordingTest;
using namespace RecordingIntegration;
using namespace std::chrono_literals;

namespace {
struct Timing {
    std::mutex mutex;
    std::vector<double> encode_ms;
};
class TimedEncoder final : public H264Encoder {
public:
    TimedEncoder(std::unique_ptr<H264Encoder> encoder_, std::shared_ptr<Timing> timing_)
        : encoder(std::move(encoder_)), timing(std::move(timing_)) {}
    std::string Name() const override {
        return encoder->Name();
    }
    bool IsHardware() const override {
        return encoder->IsHardware();
    }
    bool Open(const EncoderConfig& config, std::string& error) override {
        return encoder->Open(config, error);
    }
    bool Encode(const Nv12Frame& frame, s64 pts, const PacketSink& sink,
                std::string& error) override {
        const auto start = std::chrono::steady_clock::now();
        const bool result = encoder->Encode(frame, pts, sink, error);
        const double elapsed =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        std::lock_guard lock(timing->mutex);
        timing->encode_ms.push_back(elapsed);
        return result;
    }
    bool Finish(const PacketSink& sink, std::string& error) override {
        return encoder->Finish(sink, error);
    }
    std::vector<u8> ParameterSets() const override {
        return encoder->ParameterSets();
    }

private:
    std::unique_ptr<H264Encoder> encoder;
    std::shared_ptr<Timing> timing;
};
bool WaitUntil(const std::function<bool()>& predicate, std::chrono::seconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}
struct Recording {
    bool opened{};
    bool completed{};
    std::string name;
    std::string error;
    SessionStats stats;
    std::shared_ptr<Timing> timing{std::make_shared<Timing>()};
    std::vector<double> conversion_ms;
};
Recording Record(std::unique_ptr<H264Encoder> candidate, const std::filesystem::path& path,
                 u32 width, u32 height, u32 fps, u32 count, u32 bitrate) {
    Recording result;
    result.name = candidate->Name();
    std::vector<std::unique_ptr<H264Encoder>> candidates;
    candidates.push_back(std::make_unique<TimedEncoder>(std::move(candidate), result.timing));
    auto session =
        Session::Create({path, width, height, fps, bitrate}, std::move(candidates), result.error);
    if (!session) {
        return result;
    }
    result.opened = true;
    std::array<std::vector<u8>, Session::SLOT_COUNT> slots;
    const std::size_t pixels = static_cast<std::size_t>(width) * height;
    for (auto& slot : slots) {
        slot.resize(pixels * 4);
    }
    std::vector<u8> converted(pixels + pixels / 2);
    for (u32 i = 0; i < count; ++i) {
        if (!WaitUntil([&] { return session->AvailableSlots() != 0 || !session->WantsFrames(); },
                       30s) ||
            !session->WantsFrames()) {
            result.error = "waiting for a free slot: " + session->Stats().error;
            StopBounded(session, static_cast<s64>(count) * 1000000 / fps, 120s);
            return result;
        }
        const auto slot = session->BeginFrameAt(static_cast<s64>(i) * 1000000 / fps);
        if (!slot || *slot >= Session::SLOT_COUNT) {
            result.error = "capture slot unavailable";
            StopBounded(session, static_cast<s64>(count) * 1000000 / fps, 120s);
            return result;
        }
        FillPattern(slots[*slot], width, height, i);
        const auto start = std::chrono::steady_clock::now();
        BgraToNv12(slots[*slot].data(), width * 4, false, width, height, converted.data(), width,
                   converted.data() + pixels, width);
        result.conversion_ms.push_back(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count());
        session->SubmitFrame(*slot, i, width, height);
        session->CompleteFrames(
            [](u64) { return true; },
            [&](u32 index) { return FrameView{slots[index].data(), width * 4, false}; });
    }
    if (!StopBounded(session, static_cast<s64>(count) * 1000000 / fps, 120s)) {
        result.error = "Stop timed out";
        return result;
    }
    result.stats = session->Stats();
    result.error = result.stats.error;
    result.completed = result.stats.state == SessionStats::State::Finished;
    return result;
}
std::unique_ptr<H264Encoder> Software() {
    auto candidates = CreateMediaFoundationCandidates();
    for (auto& candidate : candidates) {
        WARN("candidate=" << candidate->Name());
    }
    for (auto& candidate : candidates) {
        if (!candidate->IsHardware()) {
            return std::move(candidate);
        }
    }
    return {};
}
struct SoftwareTake {
    TempDir dir;
    std::filesystem::path path{dir.path / "software.mp4"};
    Recording result;
    SoftwareTake() {
        auto encoder = Software();
        if (encoder) {
            result = Record(std::move(encoder), path, 320, 240, 30, 60, 0);
        } else {
            result.error = "no software H.264 MFT candidate";
        }
    }
};
SoftwareTake& SmallSoftwareTake() {
    static SoftwareTake take;
    return take;
}
void VerifyFile(const std::filesystem::path& path, u32 count, u64 duration) {
    const auto data = ReadFile(path);
    CHECK(SampleCount(data) == count);
    CHECK(MediaDuration(data) == duration);
    const Box root{"root", 0, 0, data.size()};
    const auto moov = Child(data, root, "moov");
    const auto stbl = Stbl(data, moov);
    const auto stss = Child(data, stbl, "stss");
    REQUIRE(U32(data, stss.payload + 4) > 0);
    CHECK(U32(data, stss.payload + 8) == 1);
    const auto stsd = Child(data, stbl, "stsd");
    const auto avc1 = Child(data, stsd, "avc1", 8);
    const auto avcc = Child(data, avc1, "avcC", 78);
    REQUIRE(avcc.end >= avcc.payload + 8);
    const auto sps_len = U16(data, avcc.payload + 6);
    REQUIRE(sps_len > 0);
    const auto pps = avcc.payload + 8 + sps_len;
    REQUIRE(pps + 3 <= avcc.end);
    REQUIRE(data[pps] == 1);
    CHECK(U16(data, pps + 1) > 0);
}
void VerifyDecode(const std::filesystem::path& ffmpeg, const std::filesystem::path& file, u32 width,
                  u32 height, int count, int min_unique) {
    const auto decoded = Decode(ffmpeg, file);
    INFO(decoded.errors.substr(0, 4096));
    REQUIRE_FALSE(decoded.timed_out);
    REQUIRE(decoded.exit_code == 0);
    CHECK(decoded.errors.empty());
    const auto hashes = ParseHashes(decoded.output, width, height);
    CHECK(hashes.dimensions);
    CHECK(hashes.count == count);
    CHECK(hashes.unique.size() >= static_cast<std::size_t>(min_unique));
}
void ReportTiming(const Recording& recording, const std::filesystem::path& path) {
    std::vector<double> encode;
    {
        std::lock_guard lock(recording.timing->mutex);
        encode = recording.timing->encode_ms;
    }
    const auto report = [](const std::vector<double>& values) {
        double sum = 0;
        double max = 0;
        for (double value : values) {
            sum += value;
            max = std::max(max, value);
        }
        std::ostringstream out;
        out << "mean=" << (values.empty() ? 0 : sum / static_cast<double>(values.size()))
            << " max=" << max << " ms count=" << values.size();
        return out.str();
    };
    WARN("encoder=" << recording.name << " conversion_standalone="
                    << report(recording.conversion_ms) << " encode=" << report(encode)
                    << " bytes=" << std::filesystem::file_size(path));
}
void Preserve(const std::filesystem::path& path, const std::wstring& name) {
    const auto output = Env(L"EDEN_TEST_OUTPUT_DIR");
    if (output.empty()) {
        return;
    }
    const auto destination = std::filesystem::path(output) / name;
    std::error_code ec;
    std::filesystem::copy_file(path, destination, std::filesystem::copy_options::overwrite_existing,
                               ec);
    REQUIRE_FALSE(ec);
    WARN("saved=" << destination.string());
}
} // namespace

TEST_CASE("Media Foundation software encoder records 60 frames", "[mf]") {
    const auto& take = SmallSoftwareTake();
    const auto& result = take.result;
    INFO(result.error);
    REQUIRE(result.opened);
    REQUIRE(result.completed);
    CHECK(result.stats.encoder.ends_with(" (software)"));
    CHECK(result.stats.frames == 60);
    CHECK(result.stats.dropped_frames == 0);
    REQUIRE(std::filesystem::exists(take.path));
    VerifyFile(take.path, 60, 180000);
}
TEST_CASE("Media Foundation software recording decodes all frames", "[mf][ffmpeg]") {
    const auto ffmpeg = FindFfmpeg();
    if (!ffmpeg) {
        SKIP("ffmpeg not found");
    }
    const auto& take = SmallSoftwareTake();
    const auto& result = take.result;
    INFO(result.error);
    REQUIRE(result.opened);
    REQUIRE(result.completed);
    CHECK(result.stats.frames == 60);
    CHECK(result.stats.dropped_frames == 0);
    REQUIRE(std::filesystem::exists(take.path));
    VerifyFile(take.path, 60, 180000);
    VerifyDecode(*ffmpeg, take.path, 320, 240, 60, 58);
}
TEST_CASE("Media Foundation hardware encoders record 1080p60", "[mf][hardware]") {
    auto candidates = CreateMediaFoundationCandidates();
    std::vector<std::unique_ptr<H264Encoder>> hardware;
    for (auto& candidate : candidates) {
        WARN("candidate=" << candidate->Name());
        if (candidate->IsHardware()) {
            hardware.push_back(std::move(candidate));
        }
    }
    if (hardware.empty()) {
        SKIP("no hardware H.264 MFT candidates");
    }
    const auto ffmpeg = FindFfmpeg();
    std::string failures;
    int opened = 0;
    unsigned index = 0;
    for (auto& candidate : hardware) {
        TempDir dir;
        const auto path = dir.path / "hardware.mp4";
        const std::string name = candidate->Name();
        const auto result = Record(std::move(candidate), path, 1920, 1080, 60, 180, 16000);
        if (!result.opened) {
            WARN("open failed: " << name << " " << result.error);
            failures += name + ": " + result.error + "; ";
            continue;
        }
        ++opened;
        INFO(result.error);
        REQUIRE(result.completed);
        CHECK(result.stats.frames == 180);
        CHECK(result.stats.dropped_frames == 0);
        REQUIRE(std::filesystem::exists(path));
        VerifyFile(path, 180, 270000);
        if (ffmpeg) {
            VerifyDecode(*ffmpeg, path, 1920, 1080, 180, 170);
        }
        ReportTiming(result, path);
        Preserve(path, L"m1-hardware-" + std::to_wstring(index++) + L"-1080p.mp4");
    }
    if (!opened) {
        SKIP("no hardware encoder opened: " << failures);
    }
}
TEST_CASE("Media Foundation software encoder records 1080p60", "[mf][software-1080p]") {
    auto encoder = Software();
    REQUIRE(encoder);
    TempDir dir;
    const auto path = dir.path / "software-1080p.mp4";
    const auto result = Record(std::move(encoder), path, 1920, 1080, 60, 180, 16000);
    INFO(result.error);
    REQUIRE(result.opened);
    REQUIRE(result.completed);
    CHECK(result.stats.frames == 180);
    CHECK(result.stats.dropped_frames == 0);
    REQUIRE(std::filesystem::exists(path));
    VerifyFile(path, 180, 270000);
    const auto ffmpeg = FindFfmpeg();
    if (ffmpeg) {
        VerifyDecode(*ffmpeg, path, 1920, 1080, 180, 170);
    }
    ReportTiming(result, path);
    Preserve(path, L"m1-software-1080p.mp4");
}
