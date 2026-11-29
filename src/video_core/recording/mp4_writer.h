// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <span>
#include <string>

#include "common/common_types.h"

namespace VideoCore::Recording {

class Mp4Writer {
public:
    struct Config {
        u32 width{};
        u32 height{};
        u32 timescale{90000};
    };
    Mp4Writer();
    ~Mp4Writer();
    /// Refuses an existing destination and writes to <path>.part until Finish.
    bool Open(const std::filesystem::path& path, const Config& config, std::string& error);
    /// Optional out-of-band Annex-B SPS and PPS.
    void SetParameterSets(std::span<const u8> annexb);
    /// Strictly increasing timestamps; the first unit must be a keyframe with known SPS/PPS.
    bool AddAccessUnit(std::span<const u8> annexb, s64 pts_us, bool keyframe, std::string& error);
    /// Checks the destination immediately before rename. The check and rename are not atomic,
    /// so another process can create the destination in between. Empty takes leave no file.
    bool Finish(s64 end_pts_us, std::string& error);
    /// Discards the temporary file; safe any time.
    void Cancel();
    [[nodiscard]] bool IsOpen() const;
    [[nodiscard]] u32 SampleCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace VideoCore::Recording
