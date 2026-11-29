// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cerrno>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#include "video_core/recording/annexb.h"
#include "video_core/recording/mp4_writer.h"

namespace VideoCore::Recording {
namespace {
using Bytes = std::vector<u8>;
void Put8(Bytes& b, u8 v) {
    b.push_back(v);
}
void Put16(Bytes& b, u16 v) {
    Put8(b, static_cast<u8>(v >> 8));
    Put8(b, static_cast<u8>(v));
}
void Put32(Bytes& b, u32 v) {
    Put16(b, static_cast<u16>(v >> 16));
    Put16(b, static_cast<u16>(v));
}
void Put64(Bytes& b, u64 v) {
    Put32(b, static_cast<u32>(v >> 32));
    Put32(b, static_cast<u32>(v));
}
void Zeros(Bytes& b, std::size_t n) {
    b.insert(b.end(), n, 0);
}
void Text(Bytes& b, const char* str, std::size_t n) {
    b.insert(b.end(), str, str + n);
}
std::size_t Begin(Bytes& b, const char* type) {
    const auto pos = b.size();
    Put32(b, 0);
    Text(b, type, 4);
    return pos;
}
void End(Bytes& b, std::size_t pos) {
    const auto size = b.size() - pos;
    if (size > std::numeric_limits<u32>::max()) {
        throw std::length_error("MP4 box exceeds 32-bit size");
    }
    const auto value = static_cast<u32>(size);
    b[pos] = static_cast<u8>(value >> 24);
    b[pos + 1] = static_cast<u8>(value >> 16);
    b[pos + 2] = static_cast<u8>(value >> 8);
    b[pos + 3] = static_cast<u8>(value);
}
void Full(Bytes& b, u8 version, u32 flags) {
    Put32(b, (static_cast<u32>(version) << 24) | flags);
}
void Matrix(Bytes& b) {
    constexpr std::array<u32, 9> matrix{0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000};
    for (u32 v : matrix) {
        Put32(b, v);
    }
}
std::string SystemMessage() {
    return errno ? std::error_code(errno, std::generic_category()).message() : "I/O error";
}
struct Sample {
    u64 offset;
    u32 size;
    s64 pts;
    bool keyframe;
};
bool Ticks(s64 pts, s64 base, u32 timescale, u64& result) {
    if (pts < base) {
        return false;
    }
    const u64 delta = static_cast<u64>(pts) - static_cast<u64>(base);
    const u64 seconds = delta / 1000000;
    const u64 remainder = delta % 1000000;
    if (seconds > (std::numeric_limits<u64>::max() - timescale) / timescale) {
        return false;
    }
    result = seconds * timescale + (remainder * timescale + 500000) / 1000000;
    return true;
}
Bytes MakeMoov(const Mp4Writer::Config& config, const std::vector<Sample>& samples,
               const Bytes& sps, const Bytes& pps, s64 end_pts) {
    std::vector<u64> ticks;
    ticks.reserve(samples.size());
    for (const auto& sample : samples) {
        u64 tick{};
        if (!Ticks(sample.pts, samples.front().pts, config.timescale, tick)) {
            throw std::runtime_error("sample timestamp out of range");
        }
        ticks.push_back(tick);
    }
    u64 end_tick{};
    if (end_pts >= samples.front().pts &&
        !Ticks(end_pts, samples.front().pts, config.timescale, end_tick)) {
        throw std::runtime_error("end timestamp out of range");
    }
    std::vector<u32> durations;
    durations.reserve(samples.size());
    for (std::size_t i = 0; i < ticks.size(); ++i) {
        const u64 duration = i + 1 < ticks.size() ? ticks[i + 1] - ticks[i]
                                                  : (end_tick > ticks[i] ? end_tick - ticks[i] : 1);
        if (duration > std::numeric_limits<u32>::max()) {
            throw std::runtime_error("sample duration out of range");
        }
        durations.push_back(static_cast<u32>(duration));
    }
    if (ticks.back() > std::numeric_limits<u64>::max() - durations.back()) {
        throw std::runtime_error("duration out of range");
    }
    const u64 duration = ticks.back() + durations.back();
    const bool wide = duration > std::numeric_limits<u32>::max();
    if (sps.size() < 4 || sps.size() > 65535 || pps.empty() || pps.size() > 65535) {
        throw std::runtime_error("invalid SPS or PPS");
    }
    Bytes b;
    const auto moov = Begin(b, "moov");
    const auto mvhd = Begin(b, "mvhd");
    Full(b, wide ? 1 : 0, 0);
    if (wide) {
        Put64(b, 0);
        Put64(b, 0);
        Put32(b, config.timescale);
        Put64(b, duration);
    } else {
        Put32(b, 0);
        Put32(b, 0);
        Put32(b, config.timescale);
        Put32(b, static_cast<u32>(duration));
    }
    Put32(b, 0x10000);
    Put16(b, 0x100);
    Zeros(b, 10);
    Matrix(b);
    Zeros(b, 24);
    Put32(b, 2);
    End(b, mvhd);
    const auto trak = Begin(b, "trak");
    const auto tkhd = Begin(b, "tkhd");
    Full(b, wide ? 1 : 0, 7);
    if (wide) {
        Put64(b, 0);
        Put64(b, 0);
        Put32(b, 1);
        Put32(b, 0);
        Put64(b, duration);
    } else {
        Put32(b, 0);
        Put32(b, 0);
        Put32(b, 1);
        Put32(b, 0);
        Put32(b, static_cast<u32>(duration));
    }
    Zeros(b, 16);
    Matrix(b);
    Put32(b, config.width << 16);
    Put32(b, config.height << 16);
    End(b, tkhd);
    const auto mdia = Begin(b, "mdia");
    const auto mdhd = Begin(b, "mdhd");
    Full(b, wide ? 1 : 0, 0);
    if (wide) {
        Put64(b, 0);
        Put64(b, 0);
        Put32(b, config.timescale);
        Put64(b, duration);
    } else {
        Put32(b, 0);
        Put32(b, 0);
        Put32(b, config.timescale);
        Put32(b, static_cast<u32>(duration));
    }
    Put16(b, 0x55c4);
    Put16(b, 0);
    End(b, mdhd);
    const auto hdlr = Begin(b, "hdlr");
    Full(b, 0, 0);
    Put32(b, 0);
    Text(b, "vide", 4);
    Zeros(b, 12);
    Text(b, "VideoHandler", 12);
    Put8(b, 0);
    End(b, hdlr);
    const auto minf = Begin(b, "minf");
    const auto vmhd = Begin(b, "vmhd");
    Full(b, 0, 1);
    Zeros(b, 8);
    End(b, vmhd);
    const auto dinf = Begin(b, "dinf");
    const auto dref = Begin(b, "dref");
    Full(b, 0, 0);
    Put32(b, 1);
    const auto url = Begin(b, "url ");
    Full(b, 0, 1);
    End(b, url);
    End(b, dref);
    End(b, dinf);
    const auto stbl = Begin(b, "stbl");
    const auto stsd = Begin(b, "stsd");
    Full(b, 0, 0);
    Put32(b, 1);
    const auto avc1 = Begin(b, "avc1");
    Zeros(b, 6);
    Put16(b, 1);
    Zeros(b, 16);
    Put16(b, static_cast<u16>(config.width));
    Put16(b, static_cast<u16>(config.height));
    Put32(b, 0x480000);
    Put32(b, 0x480000);
    Put32(b, 0);
    Put16(b, 1);
    Zeros(b, 32);
    Put16(b, 0x18);
    Put16(b, 0xffff);
    const auto avcc = Begin(b, "avcC");
    Put8(b, 1);
    Put8(b, sps[1]);
    Put8(b, sps[2]);
    Put8(b, sps[3]);
    Put8(b, 0xff);
    Put8(b, 0xe1);
    Put16(b, static_cast<u16>(sps.size()));
    b.insert(b.end(), sps.begin(), sps.end());
    Put8(b, 1);
    Put16(b, static_cast<u16>(pps.size()));
    b.insert(b.end(), pps.begin(), pps.end());
    End(b, avcc);
    const auto colr = Begin(b, "colr");
    Text(b, "nclx", 4);
    Put16(b, 1);
    Put16(b, 1);
    Put16(b, 1);
    Put8(b, 0);
    End(b, colr);
    End(b, avc1);
    End(b, stsd);
    const auto stts = Begin(b, "stts");
    Full(b, 0, 0);
    std::vector<std::pair<u32, u32>> runs;
    for (u32 d : durations) {
        if (!runs.empty() && runs.back().second == d &&
            runs.back().first < std::numeric_limits<u32>::max()) {
            ++runs.back().first;
        } else {
            runs.emplace_back(1, d);
        }
    }
    Put32(b, static_cast<u32>(runs.size()));
    for (const auto& [count, d] : runs) {
        Put32(b, count);
        Put32(b, d);
    }
    End(b, stts);
    const auto stss = Begin(b, "stss");
    Full(b, 0, 0);
    const auto keys =
        std::count_if(samples.begin(), samples.end(), [](const Sample& s) { return s.keyframe; });
    Put32(b, static_cast<u32>(keys));
    for (std::size_t i = 0; i < samples.size(); ++i) {
        if (samples[i].keyframe) {
            Put32(b, static_cast<u32>(i + 1));
        }
    }
    End(b, stss);
    const auto stsc = Begin(b, "stsc");
    Full(b, 0, 0);
    Put32(b, 1);
    Put32(b, 1);
    Put32(b, 1);
    Put32(b, 1);
    End(b, stsc);
    const auto stsz = Begin(b, "stsz");
    Full(b, 0, 0);
    Put32(b, 0);
    Put32(b, static_cast<u32>(samples.size()));
    for (const auto& s : samples) {
        Put32(b, s.size);
    }
    End(b, stsz);
    const auto co64 = Begin(b, "co64");
    Full(b, 0, 0);
    Put32(b, static_cast<u32>(samples.size()));
    for (const auto& s : samples) {
        Put64(b, s.offset);
    }
    End(b, co64);
    End(b, stbl);
    End(b, minf);
    End(b, mdia);
    End(b, trak);
    End(b, moov);
    return b;
}
} // namespace

struct Mp4Writer::Impl {
    std::ofstream file;
    std::filesystem::path destination;
    std::filesystem::path part;
    Config config;
    std::vector<Sample> samples;
    Bytes sps, pps;
    u64 mdat_start{};
    bool open{};
    bool owns_part{};
    void Reset(std::string* error = nullptr) {
        if (file.is_open()) {
            file.close();
        }
        if (owns_part) {
            std::error_code ec;
            std::filesystem::remove(part, ec);
            if (ec && error) {
                *error += "; removing temporary file: " + ec.message();
            }
        }
        owns_part = false;
        open = false;
        samples.clear();
        sps.clear();
        pps.clear();
    }
    bool Fail(std::string& error, const std::string& message) {
        error = message;
        Reset(&error);
        return false;
    }
    bool Write(const u8* data, std::size_t size) {
        if (size > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max())) {
            return false;
        }
        file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
        return static_cast<bool>(file);
    }
    bool Write(const Bytes& b) {
        return Write(b.data(), b.size());
    }
    bool Position(u64& offset) {
        const auto position = file.tellp();
        if (position == std::streampos(-1)) {
            return false;
        }
        offset = static_cast<u64>(static_cast<std::streamoff>(position));
        return true;
    }
    void Extract(std::span<const u8> data, bool replace = false) {
        for (const auto& unit : SplitAnnexB(data)) {
            if (unit.type >= 1 && unit.type <= 5) {
                break;
            }
            if (unit.type == 7 && (replace || sps.empty())) {
                sps.assign(unit.data, unit.data + unit.size);
            }
            if (unit.type == 8 && (replace || pps.empty())) {
                pps.assign(unit.data, unit.data + unit.size);
            }
        }
    }
};

Mp4Writer::Mp4Writer() : impl(std::make_unique<Impl>()) {}
Mp4Writer::~Mp4Writer() {
    Cancel();
}
bool Mp4Writer::Open(const std::filesystem::path& path, const Config& config, std::string& error) {
    if (impl->open) {
        return impl->Fail(error, "writer already open");
    }
    impl->Reset();
    if (!config.width || !config.height || config.width > 65535 || config.height > 65535 ||
        !config.timescale) {
        return impl->Fail(error, "invalid MP4 dimensions or timescale");
    }
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        return impl->Fail(error, "destination already exists");
    }
    if (ec) {
        return impl->Fail(error, "checking destination: " + ec.message());
    }
    impl->destination = path;
    impl->part = path;
    impl->part += ".part";
    impl->config = config;
    if (std::filesystem::exists(impl->part, ec)) {
        return impl->Fail(error, "temporary file already exists");
    }
    if (ec) {
        return impl->Fail(error, "checking temporary file: " + ec.message());
    }
    errno = 0;
    impl->file.open(impl->part, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!impl->file) {
        return impl->Fail(error, "opening temporary file: " + SystemMessage());
    }
    impl->owns_part = true;
    Bytes ftyp;
    const auto box = Begin(ftyp, "ftyp");
    Text(ftyp, "isom", 4);
    Put32(ftyp, 512);
    Text(ftyp, "isomiso2avc1mp41", 16);
    End(ftyp, box);
    if (!impl->Write(ftyp) || !impl->Position(impl->mdat_start)) {
        return impl->Fail(error, "writing ftyp: " + SystemMessage());
    }
    Bytes mdat;
    Put32(mdat, 1);
    Text(mdat, "mdat", 4);
    Put64(mdat, 0);
    if (!impl->Write(mdat)) {
        return impl->Fail(error, "writing mdat: " + SystemMessage());
    }
    impl->open = true;
    error.clear();
    return true;
}
void Mp4Writer::SetParameterSets(std::span<const u8> annexb) {
    if (impl->open) {
        impl->Extract(annexb);
    }
}
bool Mp4Writer::AddAccessUnit(std::span<const u8> annexb, s64 pts_us, bool keyframe,
                              std::string& error) {
    if (!impl->open) {
        return impl->Fail(error, "writer is not open");
    }
    if (!impl->samples.empty() && pts_us <= impl->samples.back().pts) {
        return impl->Fail(error, "timestamps must be strictly increasing: previous=" +
                                     std::to_string(impl->samples.back().pts) +
                                     " current=" + std::to_string(pts_us));
    }
    if (impl->samples.empty() && !keyframe) {
        return impl->Fail(error, "first sample must be a keyframe");
    }
    const auto units = SplitAnnexB(annexb);
    if (impl->samples.empty()) {
        impl->Extract(annexb, true);
    }
    if (impl->samples.empty() && (impl->sps.empty() || impl->pps.empty())) {
        return impl->Fail(error, "first sample needs SPS and PPS");
    }
    u64 size = 0;
    for (const auto& unit : units) {
        if (unit.type == 7 || unit.type == 8 || unit.type == 9) {
            continue;
        }
        if (unit.size > std::numeric_limits<u32>::max()) {
            return impl->Fail(error, "NAL unit is too large");
        }
        size += 4 + unit.size;
        if (size > std::numeric_limits<u32>::max()) {
            return impl->Fail(error, "sample is too large");
        }
    }
    if (!size || impl->samples.size() == std::numeric_limits<u32>::max()) {
        return impl->Fail(error, "empty sample or too many samples");
    }
    u64 offset{};
    if (!impl->Position(offset)) {
        return impl->Fail(error, "getting sample offset: " + SystemMessage());
    }
    for (const auto& unit : units) {
        if (unit.type == 7 || unit.type == 8 || unit.type == 9) {
            continue;
        }
        Bytes length;
        Put32(length, static_cast<u32>(unit.size));
        if (!impl->Write(length) || !impl->Write(unit.data, unit.size)) {
            return impl->Fail(error, "writing sample: " + SystemMessage());
        }
    }
    impl->samples.push_back({offset, static_cast<u32>(size), pts_us, keyframe});
    error.clear();
    return true;
}
bool Mp4Writer::Finish(s64 end_pts_us, std::string& error) {
    if (!impl->open) {
        return impl->Fail(error, "writer is not open");
    }
    if (impl->samples.empty()) {
        return impl->Fail(error, "recording has no samples");
    }
    try {
        u64 end{};
        if (!impl->Position(end)) {
            return impl->Fail(error, "getting mdat size: " + SystemMessage());
        }
        const auto moov = MakeMoov(impl->config, impl->samples, impl->sps, impl->pps, end_pts_us);
        if (!impl->Write(moov)) {
            return impl->Fail(error, "writing moov: " + SystemMessage());
        }
        if (impl->mdat_start > static_cast<u64>(std::numeric_limits<std::streamoff>::max()) - 8) {
            return impl->Fail(error, "mdat offset out of range");
        }
        impl->file.seekp(static_cast<std::streamoff>(impl->mdat_start + 8));
        Bytes size;
        Put64(size, end - impl->mdat_start);
        if (!impl->file || !impl->Write(size)) {
            return impl->Fail(error, "patching mdat: " + SystemMessage());
        }
        impl->file.flush();
        if (!impl->file) {
            return impl->Fail(error, "flushing MP4: " + SystemMessage());
        }
        impl->file.close();
        if (!impl->file) {
            return impl->Fail(error, "closing MP4: " + SystemMessage());
        }
        std::error_code ec;
        if (std::filesystem::exists(impl->destination, ec)) {
            return impl->Fail(error, "destination already exists");
        }
        if (ec) {
            return impl->Fail(error, "checking destination: " + ec.message());
        }
        std::filesystem::rename(impl->part, impl->destination, ec);
        if (ec) {
            return impl->Fail(error, "publishing MP4: " + ec.message());
        }
        impl->owns_part = false;
        impl->open = false;
        error.clear();
        return true;
    } catch (const std::exception& ex) {
        return impl->Fail(error, ex.what());
    }
}
void Mp4Writer::Cancel() {
    impl->Reset();
}
bool Mp4Writer::IsOpen() const {
    return impl->open;
}
u32 Mp4Writer::SampleCount() const {
    return static_cast<u32>(impl->samples.size());
}

} // namespace VideoCore::Recording
