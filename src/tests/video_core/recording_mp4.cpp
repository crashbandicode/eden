// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "recording_test_util.h"
#include "video_core/recording/mp4_writer.h"

using namespace VideoCore::Recording;
using namespace RecordingTest;

TEST_CASE("MP4 writes AVC samples and a complete seekable index", "[recording][mp4]") {
    TempDir dir;
    const auto path = dir.path / "take.mp4";
    std::string error;
    Mp4Writer writer;
    REQUIRE(writer.Open(path, {1920, 1080, 90000}, error));
    REQUIRE(writer.IsOpen());
    REQUIRE_FALSE(std::filesystem::exists(path));
    REQUIRE(std::filesystem::exists(Part(path)));
    constexpr std::array<s64, 5> pts{0, 16667, 33333, 50000, 66667};
    for (int i = 0; i < 5; ++i) {
        const bool key = i == 0 || i == 3;
        const auto unit = AccessUnit(i, key, key);
        REQUIRE(writer.AddAccessUnit(unit, pts[static_cast<std::size_t>(i)], key, error));
    }
    REQUIRE(writer.SampleCount() == 5);
    REQUIRE(writer.Finish(100000, error));
    REQUIRE_FALSE(writer.IsOpen());
    REQUIRE(std::filesystem::exists(path));
    REQUIRE_FALSE(std::filesystem::exists(Part(path)));
    const auto d = ReadFile(path);
    const auto top = Boxes(d, 0, d.size());
    REQUIRE(top.size() == 3);
    CHECK(top[0].type == "ftyp");
    CHECK(top[1].type == "mdat");
    CHECK(top[2].type == "moov");
    CHECK(U32(d, top[1].start) == 1);
    CHECK(U64(d, top[1].start + 8) == top[1].end - top[1].start);
    REQUIRE(top[0].end >= top[0].payload + 8);
    CHECK(std::string(reinterpret_cast<const char*>(d.data() + top[0].payload), 4) == "isom");
    bool has_avc1 = false;
    for (auto p = top[0].payload + 8; p + 4 <= top[0].end; p += 4) {
        if (std::string(reinterpret_cast<const char*>(d.data() + p), 4) == "avc1") {
            has_avc1 = true;
        }
    }
    CHECK(has_avc1);
    const auto moov = top[2];
    const auto mvhd = Child(d, moov, "mvhd");
    const auto trak = Child(d, moov, "trak");
    const auto tkhd = Child(d, trak, "tkhd");
    const auto mdia = Child(d, trak, "mdia");
    const auto mdhd = Child(d, mdia, "mdhd");
    const auto hdlr = Child(d, mdia, "hdlr");
    const auto minf = Child(d, mdia, "minf");
    const auto vmhd = Child(d, minf, "vmhd");
    const auto dinf = Child(d, minf, "dinf");
    const auto dref = Child(d, dinf, "dref");
    const auto url = Child(d, dref, "url ", 8);
    const auto stbl = Child(d, minf, "stbl");
    CHECK(vmhd.type == "vmhd");
    CHECK(U32(d, url.payload) == 1);
    CHECK(U32(d, dref.payload + 4) == 1);
    CHECK(std::string(reinterpret_cast<const char*>(d.data() + hdlr.payload + 8), 4) == "vide");
    const bool md64 = d.at(mdhd.payload) == 1;
    const bool mv64 = d.at(mvhd.payload) == 1;
    const bool tk64 = d.at(tkhd.payload) == 1;
    CHECK(U32(d, mdhd.payload + (md64 ? 20 : 12)) == 90000);
    CHECK((md64 ? U64(d, mdhd.payload + 24) : U32(d, mdhd.payload + 16)) == 9000);
    CHECK(U32(d, mvhd.payload + (mv64 ? 20 : 12)) == 90000);
    CHECK((mv64 ? U64(d, mvhd.payload + 24) : U32(d, mvhd.payload + 16)) == 9000);
    CHECK((tk64 ? U64(d, tkhd.payload + 28) : U32(d, tkhd.payload + 20)) == 9000);
    REQUIRE(tkhd.end >= tkhd.payload + 8);
    CHECK(U32(d, tkhd.end - 8) == (1920U << 16));
    CHECK(U32(d, tkhd.end - 4) == (1080U << 16));
    const auto stsd = Child(d, stbl, "stsd");
    CHECK(U32(d, stsd.payload + 4) == 1);
    const auto avc1 = Child(d, stsd, "avc1", 8);
    CHECK(U16(d, avc1.payload + 24) == 1920);
    CHECK(U16(d, avc1.payload + 26) == 1080);
    const auto avcc = Child(d, avc1, "avcC", 78);
    const auto colr = Child(d, avc1, "colr", 78);
    REQUIRE(avcc.end >= avcc.payload + 8 + SPS.size() + 3 + PPS.size());
    CHECK(d[avcc.payload] == 1);
    CHECK(d[avcc.payload + 1] == 0x64);
    CHECK(d[avcc.payload + 2] == 0);
    CHECK(d[avcc.payload + 3] == 0x28);
    CHECK((d[avcc.payload + 4] & 3) == 3);
    CHECK((d[avcc.payload + 5] & 0x1f) == 1);
    CHECK(U16(d, avcc.payload + 6) == SPS.size());
    CHECK(std::equal(SPS.begin(), SPS.end(),
                     d.begin() + static_cast<std::ptrdiff_t>(avcc.payload + 8)));
    const auto pps_pos = avcc.payload + 8 + SPS.size();
    CHECK(d[pps_pos] == 1);
    CHECK(U16(d, pps_pos + 1) == PPS.size());
    CHECK(std::equal(PPS.begin(), PPS.end(), d.begin() + static_cast<std::ptrdiff_t>(pps_pos + 3)));
    REQUIRE(colr.end >= colr.payload + 11);
    CHECK(std::string(reinterpret_cast<const char*>(d.data() + colr.payload), 4) == "nclx");
    CHECK(U16(d, colr.payload + 4) == 1);
    CHECK(U16(d, colr.payload + 6) == 1);
    CHECK(U16(d, colr.payload + 8) == 1);
    CHECK((d[colr.payload + 10] & 0x80) == 0);
    const auto stts = Child(d, stbl, "stts");
    const u32 runs = U32(d, stts.payload + 4);
    std::vector<u32> durations;
    for (u32 i = 0; i < runs; ++i) {
        const auto pos = stts.payload + 8 + static_cast<std::size_t>(i) * 8;
        const u32 count = U32(d, pos);
        REQUIRE(count <= 5);
        durations.insert(durations.end(), count, U32(d, pos + 4));
    }
    CHECK((durations == std::vector<u32>{1500, 1500, 1500, 1500, 3000}));
    CHECK(runs == 2);
    const auto stss = Child(d, stbl, "stss");
    REQUIRE(U32(d, stss.payload + 4) == 2);
    CHECK(U32(d, stss.payload + 8) == 1);
    CHECK(U32(d, stss.payload + 12) == 4);
    const auto stsc = Child(d, stbl, "stsc");
    REQUIRE(U32(d, stsc.payload + 4) == 1);
    CHECK(U32(d, stsc.payload + 8) == 1);
    CHECK(U32(d, stsc.payload + 12) == 1);
    CHECK(U32(d, stsc.payload + 16) == 1);
    const auto stsz = Child(d, stbl, "stsz");
    CHECK(U32(d, stsz.payload + 4) == 0);
    REQUIRE(U32(d, stsz.payload + 8) == 5);
    const auto co64 = Child(d, stbl, "co64");
    REQUIRE(U32(d, co64.payload + 4) == 5);
    for (u32 i = 0; i < 5; ++i) {
        const u32 size = U32(d, stsz.payload + 12 + static_cast<std::size_t>(i) * 4);
        const u64 offset = U64(d, co64.payload + 8 + static_cast<std::size_t>(i) * 8);
        REQUIRE(offset >= top[1].payload);
        REQUIRE(offset <= top[1].end);
        REQUIRE(size <= top[1].end - offset);
        REQUIRE(size == 6);
        const auto pos = static_cast<std::size_t>(offset);
        CHECK(U32(d, pos) == 2);
        CHECK(d[pos + 4] == (i == 0 || i == 3 ? 0x65 : 0x41));
        CHECK(d[pos + 5] == static_cast<u8>(0x80 + i));
    }
}

TEST_CASE("MP4 refuses existing files without replacing them", "[recording][mp4]") {
    TempDir dir;
    const auto path = dir.path / "existing.mp4";
    {
        std::ofstream out(path, std::ios::binary);
        out << "keep";
    }
    Mp4Writer writer;
    std::string error;
    REQUIRE_FALSE(writer.Open(path, {64, 48, 90000}, error));
    CHECK_FALSE(error.empty());
    CHECK((ReadFile(path) == std::vector<u8>{'k', 'e', 'e', 'p'}));
    error.clear();
    REQUIRE(writer.Open(dir.path / "fresh.mp4", {64, 48, 90000}, error));
    writer.Cancel();
}

TEST_CASE("MP4 temporary file lifecycle and sample preconditions", "[recording][mp4]") {
    TempDir dir;
    const auto path = dir.path / "take.mp4";
    std::string error;
    Mp4Writer writer;
    REQUIRE(writer.Open(path, {64, 48, 90000}, error));
    REQUIRE_FALSE(std::filesystem::exists(path));
    REQUIRE(std::filesystem::exists(Part(path)));
    SECTION("empty finish") {
        REQUIRE_FALSE(writer.Finish(100000, error));
        CHECK_FALSE(error.empty());
        CHECK_FALSE(std::filesystem::exists(path));
        CHECK_FALSE(std::filesystem::exists(Part(path)));
    }
    SECTION("cancel") {
        writer.Cancel();
        CHECK_FALSE(std::filesystem::exists(path));
        CHECK_FALSE(std::filesystem::exists(Part(path)));
        CHECK_FALSE(writer.IsOpen());
    }
    SECTION("first is not keyframe") {
        REQUIRE_FALSE(writer.AddAccessUnit(AccessUnit(0, false, true), 0, false, error));
        CHECK_FALSE(error.empty());
    }
    SECTION("first lacks parameter sets") {
        REQUIRE_FALSE(writer.AddAccessUnit(AccessUnit(0, true, false), 0, true, error));
        CHECK_FALSE(error.empty());
    }
    SECTION("non-increasing timestamps") {
        REQUIRE(writer.AddAccessUnit(AccessUnit(0, true, true), 10, true, error));
        REQUIRE_FALSE(writer.AddAccessUnit(AccessUnit(1, false, false), 10, false, error));
        CHECK_FALSE(error.empty());
    }
    SECTION("destination appears during take") {
        REQUIRE(writer.AddAccessUnit(AccessUnit(0, true, true), 0, true, error));
        {
            std::ofstream out(path, std::ios::binary);
            out << "keep";
        }
        REQUIRE_FALSE(writer.Finish(16667, error));
        CHECK_FALSE(error.empty());
        CHECK((ReadFile(path) == std::vector<u8>{'k', 'e', 'e', 'p'}));
    }
}

TEST_CASE("MP4 uses out of band parameter sets", "[recording][mp4]") {
    TempDir dir;
    const auto path = dir.path / "take.mp4";
    std::string error;
    Mp4Writer writer;
    REQUIRE(writer.Open(path, {64, 48, 90000}, error));
    writer.SetParameterSets(ParameterSets());
    REQUIRE(writer.AddAccessUnit(AccessUnit(0, true, false), 0, true, error));
    REQUIRE(writer.Finish(16667, error));
    const auto d = ReadFile(path);
    const Box root{"root", 0, 0, d.size()};
    const auto moov = Child(d, root, "moov");
    const auto stsd = Child(d, Stbl(d, moov), "stsd");
    const auto avc1 = Child(d, stsd, "avc1", 8);
    const auto avcc = Child(d, avc1, "avcC", 78);
    REQUIRE(avcc.end >= avcc.payload + 8 + SPS.size() + 3 + PPS.size());
    CHECK(U16(d, avcc.payload + 6) == SPS.size());
    CHECK(std::equal(SPS.begin(), SPS.end(),
                     d.begin() + static_cast<std::ptrdiff_t>(avcc.payload + 8)));
    const auto pps = avcc.payload + 8 + SPS.size();
    CHECK(d[pps] == 1);
    CHECK(U16(d, pps + 1) == PPS.size());
    CHECK(std::equal(PPS.begin(), PPS.end(), d.begin() + static_cast<std::ptrdiff_t>(pps + 3)));
}

TEST_CASE("MP4 gives the last sample at least one tick", "[recording][mp4]") {
    TempDir dir;
    const auto path = dir.path / "take.mp4";
    std::string error;
    Mp4Writer writer;
    REQUIRE(writer.Open(path, {64, 48, 90000}, error));
    REQUIRE(writer.AddAccessUnit(AccessUnit(0, true, true), 0, true, error));
    REQUIRE(writer.Finish(0, error));
    const auto d = ReadFile(path);
    const Box root{"root", 0, 0, d.size()};
    const auto moov = Child(d, root, "moov");
    const auto stts = Child(d, Stbl(d, moov), "stts");
    REQUIRE(U32(d, stts.payload + 4) == 1);
    CHECK(U32(d, stts.payload + 8) == 1);
    CHECK(U32(d, stts.payload + 12) == 1);
    CHECK(MediaDuration(d) == 1);
}

TEST_CASE("MP4 prefers in-band parameter sets over stale encoder metadata", "[recording][mp4]") {
    TempDir dir;
    const auto path = dir.path / "in-band.mp4";
    std::string error;
    Mp4Writer writer;
    REQUIRE(writer.Open(path, {1920, 1080, 90000}, error));
    const std::vector<u8> stale{0, 0, 0, 1, 0x67, 0x42, 0, 0x1e, 0xac, 0, 0, 0, 1, 0x68, 0x11};
    writer.SetParameterSets(stale);
    REQUIRE(writer.AddAccessUnit(AccessUnit(0, true, true), 0, true, error));
    REQUIRE(writer.Finish(16667, error));
    const auto d = ReadFile(path);
    const Box root{"root", 0, 0, d.size()};
    const auto moov = Child(d, root, "moov");
    const auto stsd = Child(d, Stbl(d, moov), "stsd");
    const auto avc1 = Child(d, stsd, "avc1", 8);
    const auto avcc = Child(d, avc1, "avcC", 78);
    REQUIRE(avcc.end >= avcc.payload + 8 + SPS.size() + 3 + PPS.size());
    CHECK(U16(d, avcc.payload + 6) == SPS.size());
    CHECK(std::equal(SPS.begin(), SPS.end(),
                     d.begin() + static_cast<std::ptrdiff_t>(avcc.payload + 8)));
    const auto pps = avcc.payload + 8 + SPS.size();
    CHECK(d[pps] == 1);
    CHECK(U16(d, pps + 1) == PPS.size());
    CHECK(std::equal(PPS.begin(), PPS.end(), d.begin() + static_cast<std::ptrdiff_t>(pps + 3)));
}

TEST_CASE("MP4 writer can open a new take after finishing", "[recording][mp4]") {
    TempDir dir;
    std::string error;
    Mp4Writer writer;
    const auto first = dir.path / "first.mp4";
    const auto second = dir.path / "second.mp4";
    REQUIRE(writer.Open(first, {64, 48, 90000}, error));
    REQUIRE(writer.AddAccessUnit(AccessUnit(0, true, true), 0, true, error));
    REQUIRE(writer.Finish(16667, error));
    REQUIRE(writer.Open(second, {64, 48, 90000}, error));
    CHECK(writer.SampleCount() == 0);
    REQUIRE(writer.AddAccessUnit(AccessUnit(0, true, true), 0, true, error));
    REQUIRE(writer.Finish(16667, error));
    CHECK(SampleCount(ReadFile(first)) == 1);
    CHECK(SampleCount(ReadFile(second)) == 1);
}
