// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/recording/h264_encoder.h"
#ifdef _WIN32
#include "video_core/recording/h264_encoder_mf.h"
#endif

namespace VideoCore::Recording {
std::vector<std::unique_ptr<H264Encoder>> CreateEncoderCandidates() {
    try {
#ifdef _WIN32
        return CreateMediaFoundationCandidates();
#else
        // The libavcodec hardware and software backends are added in the next milestone.
        return {};
#endif
    } catch (...) {
        return {};
    }
}
} // namespace VideoCore::Recording
