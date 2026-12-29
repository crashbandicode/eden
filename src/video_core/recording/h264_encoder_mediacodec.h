// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/recording/h264_encoder.h"

namespace VideoCore::Recording {
/// Android: the device's own H.264 encoder through the NDK MediaCodec API, fed NV12 (or I420) byte buffers.
std::vector<std::unique_ptr<H264Encoder>> CreateMediaCodecCandidates();
} // namespace VideoCore::Recording