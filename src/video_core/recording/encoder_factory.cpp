// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <iterator>

#include "video_core/recording/h264_encoder.h"
#include "video_core/recording/h264_encoder_avcodec.h"
#ifdef _WIN32
#include "video_core/recording/h264_encoder_mf.h"
#endif
#ifdef __ANDROID__
#include "video_core/recording/h264_encoder_mediacodec.h"
#endif

namespace VideoCore::Recording {
std::vector<std::unique_ptr<H264Encoder>> CreateEncoderCandidates() {
    try {
        std::vector<std::unique_ptr<H264Encoder>> candidates;
#ifdef _WIN32
        candidates = CreateMediaFoundationCandidates();
#endif
#ifdef __ANDROID__
        candidates = CreateMediaCodecCandidates();
#endif
        auto avcodec = CreateAvcodecCandidates();
        candidates.insert(candidates.end(), std::make_move_iterator(avcodec.begin()),
                          std::make_move_iterator(avcodec.end()));
        // Prefer all hardware candidates while preserving each backend's enumeration order.
        std::stable_partition(candidates.begin(), candidates.end(),
                              [](const auto& candidate) { return candidate->IsHardware(); });
        return candidates;
    } catch (...) {
        return {};
    }
}
} // namespace VideoCore::Recording
