// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "recording_integration.h"
#include "recording_test_util.h"
#include "video_core/recording/h264_encoder.h"
#include "video_core/recording/h264_encoder_avcodec.h"
#include "video_core/recording/nv12.h"
#include "video_core/recording/session.h"

using namespace VideoCore::Recording;
using namespace RecordingIntegration;
using namespace RecordingTest;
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
        const bool ok = encoder->Encode(frame, pts, sink, error);
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        std::lock_guard lock(timing->mutex);
        timing->encode_ms.push_back(ms);
        return ok;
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

struct Recording {
    bool opened{};
    std::string name;
    std::string error;
    SessionStats stats;
    std::shared_ptr<Timing> timing{std::make_shared<Timing>()};
    std::vector<double> conversion_ms;
};

struct CaptureStorage {
    TempDir dir;
    std::array<std::vector<u8>, Session::SLOT_COUNT> slots;
};

Recording Record(std::unique_ptr<H264Encoder> encoder, const std::filesystem::path& path, u32 width,
                 u32 height, u32 count, u32 bitrate, std::shared_ptr<CaptureStorage> storage) {
    Recording result;
    result.name = encoder->Name();
    std::vector<std::unique_ptr<H264Encoder>> candidates;
    candidates.push_back(std::make_unique<TimedEncoder>(std::move(encoder), result.timing));
    auto session =
        Session::Create({path, width, height, 60, bitrate}, std::move(candidates), result.error);
    if (!session) {
        return result;
    }
    result.opened = true;
    const std::size_t pixels = static_cast<std::size_t>(width) * height;
    auto& slots = storage->slots;
    for (auto& slot : slots) {
        slot.resize(pixels * 4);
    }
    std::vector<u8> converted(pixels + pixels / 2);
    for (u32 index = 0; index < count; ++index) {
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (session->AvailableSlots() == 0 && session->WantsFrames() &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(2ms);
        }
        if (!session->WantsFrames() || session->AvailableSlots() == 0) {
            result.error = "waiting for a free slot: " + session->Stats().error;
            break;
        }
        const auto slot = session->BeginFrameAt(static_cast<s64>(index) * 1000000 / 60);
        if (!slot) {
            result.error = "capture slot unavailable";
            break;
        }
        FillPattern(slots[*slot], width, height, index);
        const auto start = std::chrono::steady_clock::now();
        BgraToNv12(slots[*slot].data(), width * 4, false, width, height, converted.data(), width,
                   converted.data() + pixels, width);
        result.conversion_ms.push_back(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count());
        session->SubmitFrame(*slot, index, width, height);
        session->CompleteFrames(
            [](u64) { return true; },
            [&](u32 slot_index) { return FrameView{slots[slot_index].data(), width * 4, false}; });
    }
    if (!StopBounded(session, static_cast<s64>(count) * 1000000 / 60, 120s, storage)) {
        result.error = "Stop timed out";
        return result;
    }
    result.stats = session->Stats();
    if (result.error.empty()) {
        result.error = result.stats.error;
    }
    return result;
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
        for (const double value : values) {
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

void RunCandidates(u32 width, u32 height, u32 count, u32 bitrate, int min_unique, bool timing) {
    auto candidates = CreateAvcodecCandidates();
    if (candidates.empty()) {
        SKIP("this FFmpeg has no H.264 encoder");
    }
    const auto ffmpeg = FindFfmpeg();
    for (auto& candidate : candidates) {
        const auto name = candidate->Name();
        const bool hardware = candidate->IsHardware();
        auto storage = std::make_shared<CaptureStorage>();
        const auto path = storage->dir.path / "avcodec.mp4";
        auto done = std::make_shared<std::promise<Recording>>();
        auto future = done->get_future();
        std::thread([encoder = std::move(candidate), path, width, height, count, bitrate, storage,
                     done]() mutable {
            try {
                done->set_value(
                    Record(std::move(encoder), path, width, height, count, bitrate, storage));
            } catch (...) {
                done->set_exception(std::current_exception());
            }
        }).detach();
        INFO(name);
        REQUIRE(future.wait_for(300s) == std::future_status::ready);
        const auto result = future.get();
        if (!result.opened && hardware) {
            WARN("open failed: " << name << " " << result.error);
            continue;
        }
        INFO(name << ": " << result.error);
        REQUIRE(result.opened);
        REQUIRE(result.error.empty());
        REQUIRE(result.stats.state == SessionStats::State::Finished);
        CHECK(result.stats.frames == count);
        CHECK(result.stats.dropped_frames == 0);
        REQUIRE(std::filesystem::exists(path));
        VerifyFile(path, count, static_cast<u64>(count) * 90000 / 60);
        if (ffmpeg) {
            VerifyDecode(*ffmpeg, path, width, height, static_cast<int>(count), min_unique);
        }
        if (timing) {
            ReportTiming(result, path);
        }
    }
}

} // namespace

TEST_CASE("libavcodec candidates are unique and factory prefers hardware", "[avcodec]") {
    std::vector<std::unique_ptr<H264Encoder>> candidates;
    REQUIRE_NOTHROW(candidates = CreateAvcodecCandidates());
    std::set<std::string> names;
    for (const auto& candidate : candidates) {
        const auto name = candidate->Name();
        CHECK(name.starts_with("avcodec:"));
        CHECK(names.insert(name).second);
    }
    REQUIRE_NOTHROW(candidates = CreateEncoderCandidates());
    bool saw_software = false;
    for (const auto& candidate : candidates) {
        if (candidate->IsHardware()) {
            CHECK_FALSE(saw_software);
        } else {
            saw_software = true;
        }
    }
}

TEST_CASE("libavcodec encoders record 720p60", "[avcodec]") {
    RunCandidates(1280, 720, 120, 0, 110, false);
}

TEST_CASE("libavcodec encoders record 1080p60", "[avcodec][timing]") {
    RunCandidates(1920, 1080, 180, 16000, 170, true);
}
