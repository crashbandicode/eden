// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/recording/h264_encoder.h"

namespace VideoCore::Recording {
std::vector<std::unique_ptr<H264Encoder>> CreateMediaFoundationCandidates();
} // namespace VideoCore::Recording
