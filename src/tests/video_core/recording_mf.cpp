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

#include "recording_test_util.h"
#include "video_core/recording/h264_encoder_mf.h"
#include "video_core/recording/nv12.h"
#include "video_core/recording/session.h"

using namespace VideoCore::Recording;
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
std::wstring Env(const wchar_t* key) {
    const DWORD length = GetEnvironmentVariableW(key, nullptr, 0);
    if (!length) {
        return {};
    }
    std::wstring result(length, L'\0');
    const DWORD actual = GetEnvironmentVariableW(key, result.data(), length);
    if (!actual || actual >= length) {
        return {};
    }
    result.resize(actual);
    return result;
}
std::optional<std::filesystem::path> FindFfmpeg() {
    const auto env = Env(L"EDEN_TEST_FFMPEG");
    if (!env.empty()) {
        const std::filesystem::path path(env);
        if (std::filesystem::is_regular_file(path)) {
            return path;
        }
    }
    const DWORD size = SearchPathW(nullptr, L"ffmpeg.exe", nullptr, 0, nullptr, nullptr);
    if (!size) {
        return std::nullopt;
    }
    std::wstring path(size, L'\0');
    const DWORD actual = SearchPathW(nullptr, L"ffmpeg.exe", nullptr, size, path.data(), nullptr);
    if (!actual || actual >= size) {
        return std::nullopt;
    }
    path.resize(actual);
    return std::filesystem::path(path);
}
struct DecodeResult {
    int exit_code{-1};
    bool timed_out{};
    std::string output;
    std::string errors;
};
DecodeResult Decode(const std::filesystem::path& ffmpeg, const std::filesystem::path& input) {
    DecodeResult result;
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE read_out{}, write_out{}, read_err{}, write_err{};
    if (!CreatePipe(&read_out, &write_out, &security, 0) ||
        !CreatePipe(&read_err, &write_err, &security, 0)) {
        if (read_out) {
            CloseHandle(read_out);
        }
        if (write_out) {
            CloseHandle(write_out);
        }
        result.errors = "CreatePipe failed";
        return result;
    }
    SetHandleInformation(read_out, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(read_err, HANDLE_FLAG_INHERIT, 0);
    std::wstring cmd = L"\"" + ffmpeg.native() + L"\" -nostdin -v error -i \"" + input.native() +
                       L"\" -fps_mode passthrough -f framemd5 -";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = write_out;
    startup.hStdError = write_err;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(ffmpeg.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &process)) {
        result.errors = "CreateProcessW failed: " + std::to_string(GetLastError());
        CloseHandle(write_out);
        CloseHandle(read_out);
        CloseHandle(write_err);
        CloseHandle(read_err);
        return result;
    }
    CloseHandle(write_out);
    CloseHandle(write_err);
    CloseHandle(process.hThread);
    const auto read_available = [](HANDLE pipe, std::string& destination) {
        DWORD available{};
        while (PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) && available) {
            std::array<char, 4096> chunk{};
            DWORD read{};
            const DWORD count = std::min<DWORD>(available, static_cast<DWORD>(chunk.size()));
            if (!ReadFile(pipe, chunk.data(), count, &read, nullptr) || !read) {
                break;
            }
            destination.append(chunk.data(), read);
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + 120s;
    for (;;) {
        read_available(read_out, result.output);
        read_available(read_err, result.errors);
        if (WaitForSingleObject(process.hProcess, 10) == WAIT_OBJECT_0) {
            read_available(read_out, result.output);
            read_available(read_err, result.errors);
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            TerminateProcess(process.hProcess, 124);
            WaitForSingleObject(process.hProcess, 5000);
            result.timed_out = true;
            break;
        }
    }
    DWORD code{};
    GetExitCodeProcess(process.hProcess, &code);
    result.exit_code = static_cast<int>(code);
    CloseHandle(process.hProcess);
    CloseHandle(read_out);
    CloseHandle(read_err);
    return result;
}
struct FrameHashes {
    int count{};
    std::set<std::string> unique;
    bool dimensions{};
};
FrameHashes ParseHashes(const std::string& output, u32 width, u32 height) {
    FrameHashes hashes;
    std::istringstream lines(output);
    std::string line;
    const auto dimensions = std::to_string(width) + "x" + std::to_string(height);
    while (std::getline(lines, line)) {
        if (line.starts_with("#dimensions") && line.find(dimensions) != std::string::npos) {
            hashes.dimensions = true;
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto comma = line.rfind(',');
        if (comma == std::string::npos) {
            continue;
        }
        std::string hash = line.substr(comma + 1);
        hash.erase(
            std::remove_if(hash.begin(), hash.end(),
                           [](unsigned char c) { return c == ' ' || c == '\r' || c == '\t'; }),
            hash.end());
        if (!hash.empty()) {
            ++hashes.count;
            hashes.unique.insert(hash);
        }
    }
    return hashes;
}
void FillPattern(std::vector<u8>& data, u32 width, u32 height, u32 frame) {
    const u32 block_x = (frame * 17) % (width - 32);
    for (u32 y = 0; y < height; ++y) {
        for (u32 x = 0; x < width; ++x) {
            const auto p = (static_cast<std::size_t>(y) * width + x) * 4;
            data[p] = static_cast<u8>((x + frame) % 256);
            data[p + 1] = static_cast<u8>((y + frame * 3) % 256);
            data[p + 2] = static_cast<u8>((x / 4 + y / 4) % 256);
            data[p + 3] = 255;
            if (x >= block_x && x < block_x + 32 && y >= 32 && y < 64) {
                data[p] = 255;
                data[p + 1] = 255;
                data[p + 2] = 255;
            }
            if (x < 16 && y < 16) {
                data[p] = static_cast<u8>(frame);
                data[p + 1] = static_cast<u8>(frame * 7);
                data[p + 2] = static_cast<u8>(frame * 13);
            }
        }
    }
}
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
bool StopBounded(std::shared_ptr<Session> session, s64 end) {
    auto done = std::make_shared<std::promise<void>>();
    auto future = done->get_future();
    std::thread([session = std::move(session), done, end] {
        session->StopAt(end);
        done->set_value();
    }).detach();
    return future.wait_for(120s) == std::future_status::ready;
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
            StopBounded(session, static_cast<s64>(count) * 1000000 / fps);
            return result;
        }
        const auto slot = session->BeginFrameAt(static_cast<s64>(i) * 1000000 / fps);
        if (!slot || *slot >= Session::SLOT_COUNT) {
            result.error = "capture slot unavailable";
            StopBounded(session, static_cast<s64>(count) * 1000000 / fps);
            return result;
        }
        FillPattern(slots[*slot], width, height, i);
        const auto start = std::chrono::steady_clock::now();
        BgraToNv12(slots[*slot].data(), width * 4, false, width, height, converted.data(), width,
                   converted.data() + pixels, width);
        result.conversion_ms.push_back(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count());
        session->SubmitFrame(*slot, i);
        session->CompleteFrames(
            [](u64) { return true; },
            [&](u32 index) { return FrameView{slots[index].data(), width * 4, false}; });
    }
    if (!StopBounded(session, static_cast<s64>(count) * 1000000 / fps)) {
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
