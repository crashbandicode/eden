// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/recording/session.h"

namespace RecordingTest {

inline bool StopBounded(std::shared_ptr<VideoCore::Recording::Session> session, s64 time,
                        std::chrono::milliseconds timeout = std::chrono::seconds(2),
                        std::shared_ptr<void> keep_alive = {}) {
    auto done = std::make_shared<std::promise<void>>();
    auto result = done->get_future();
    std::thread([session = std::move(session), done, time, keep_alive = std::move(keep_alive)] {
        session->StopAt(time);
        done->set_value();
        (void)keep_alive;
    }).detach();
    return result.wait_for(timeout) == std::future_status::ready;
}

inline const std::vector<u8> SPS{0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, 0x40, 0x78, 0x02,
                                 0x27, 0xe5, 0xc0, 0x44, 0x00, 0x00, 0x03, 0x00, 0x04,
                                 0x00, 0x00, 0x03, 0x00, 0xf0, 0x3c, 0x60, 0xc6, 0x58};
inline const std::vector<u8> PPS{0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0};

inline void AppendNal(std::vector<u8>& out, const std::vector<u8>& nal) {
    out.insert(out.end(), {0, 0, 0, 1});
    out.insert(out.end(), nal.begin(), nal.end());
}
inline std::vector<u8> ParameterSets() {
    std::vector<u8> out;
    AppendNal(out, SPS);
    AppendNal(out, PPS);
    return out;
}
inline std::vector<u8> AccessUnit(int index, bool keyframe, bool parameter_sets) {
    std::vector<u8> out;
    if (parameter_sets) {
        AppendNal(out, {0x09, 0xf0});
        AppendNal(out, SPS);
        AppendNal(out, PPS);
    }
    AppendNal(out, {static_cast<u8>(keyframe ? 0x65 : 0x41), static_cast<u8>(0x80 + index % 100)});
    return out;
}

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        static std::atomic<unsigned> counter{};
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("eden-mp4-test-" + std::to_string(now) + "-" + std::to_string(counter++));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};
inline std::filesystem::path Part(const std::filesystem::path& path) {
    auto part = path;
    part += ".part";
    return part;
}
inline std::vector<u8> ReadFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        throw std::runtime_error("could not open mp4");
    }
    const auto size = file.tellg();
    if (size < 0) {
        throw std::runtime_error("could not size mp4");
    }
    std::vector<u8> data(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(data.data()),
                   static_cast<std::streamsize>(data.size()))) {
        throw std::runtime_error("could not read mp4");
    }
    return data;
}
inline u16 U16(const std::vector<u8>& d, std::size_t p) {
    if (p > d.size() || d.size() - p < 2) {
        throw std::runtime_error("short u16");
    }
    return static_cast<u16>((static_cast<u16>(d[p]) << 8) | d[p + 1]);
}
inline u32 U32(const std::vector<u8>& d, std::size_t p) {
    if (p > d.size() || d.size() - p < 4) {
        throw std::runtime_error("short u32");
    }
    return (static_cast<u32>(d[p]) << 24) | (static_cast<u32>(d[p + 1]) << 16) |
           (static_cast<u32>(d[p + 2]) << 8) | static_cast<u32>(d[p + 3]);
}
inline u64 U64(const std::vector<u8>& d, std::size_t p) {
    return (static_cast<u64>(U32(d, p)) << 32) | U32(d, p + 4);
}
struct Box {
    std::string type;
    std::size_t start;
    std::size_t payload;
    std::size_t end;
};
inline std::vector<Box> Boxes(const std::vector<u8>& d, std::size_t start, std::size_t end) {
    if (end > d.size() || start > end) {
        throw std::runtime_error("invalid box range");
    }
    std::vector<Box> out;
    while (start < end) {
        if (end - start < 8) {
            throw std::runtime_error("short box");
        }
        const u32 short_size = U32(d, start);
        const std::size_t header = short_size == 1 ? 16 : 8;
        if (end - start < header) {
            throw std::runtime_error("short large box");
        }
        const u64 size = short_size == 1 ? U64(d, start + 8) : short_size;
        if (size < header || size > end - start) {
            throw std::runtime_error("invalid box size");
        }
        const auto box_end = start + static_cast<std::size_t>(size);
        out.push_back({std::string(reinterpret_cast<const char*>(d.data() + start + 4), 4), start,
                       start + header, box_end});
        start = box_end;
    }
    return out;
}
inline Box Child(const std::vector<u8>& d, const Box& parent, const std::string& type,
                 std::size_t skip = 0) {
    for (const auto& b : Boxes(d, parent.payload + skip, parent.end)) {
        if (b.type == type) {
            return b;
        }
    }
    throw std::runtime_error("missing box " + type);
}
inline Box Stbl(const std::vector<u8>& d, const Box& moov) {
    const auto trak = Child(d, moov, "trak");
    const auto mdia = Child(d, trak, "mdia");
    const auto minf = Child(d, mdia, "minf");
    return Child(d, minf, "stbl");
}
inline u32 SampleCount(const std::vector<u8>& d) {
    const Box root{"root", 0, 0, d.size()};
    const auto moov = Child(d, root, "moov");
    const auto stsz = Child(d, Stbl(d, moov), "stsz");
    return U32(d, stsz.payload + 8);
}
inline u64 MediaDuration(const std::vector<u8>& d) {
    const Box root{"root", 0, 0, d.size()};
    const auto moov = Child(d, root, "moov");
    const auto mdia = Child(d, Child(d, moov, "trak"), "mdia");
    const auto mdhd = Child(d, mdia, "mdhd");
    return d.at(mdhd.payload) == 1 ? U64(d, mdhd.payload + 24) : U32(d, mdhd.payload + 16);
}

} // namespace RecordingTest
