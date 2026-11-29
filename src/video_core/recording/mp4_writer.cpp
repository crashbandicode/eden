// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/recording/mp4_writer.h"

namespace VideoCore::Recording {

Mp4Writer::Mp4Writer() = default;
Mp4Writer::~Mp4Writer() { Cancel(); }
bool Mp4Writer::Open(const std::filesystem::path&, const Config&, std::string& error) {
    error = "not implemented";
    return false;
}
void Mp4Writer::SetParameterSets(std::span<const u8>) {}
bool Mp4Writer::AddAccessUnit(std::span<const u8>, s64, bool, std::string& error) {
    error = "not implemented";
    return false;
}
bool Mp4Writer::Finish(s64, std::string& error) {
    error = "not implemented";
    return false;
}
void Mp4Writer::Cancel() {}
bool Mp4Writer::IsOpen() const { return false; }
u32 Mp4Writer::SampleCount() const { return 0; }

} // namespace VideoCore::Recording
