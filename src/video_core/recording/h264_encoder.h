// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace VideoCore::Recording {

struct EncoderConfig {
    u32 width{};
    u32 height{};
    u32 fps{};
    u32 bitrate_kbps{};
};
struct Nv12Frame {
    const u8* y{};
    u32 y_stride{};
    const u8* uv{};
    u32 uv_stride{};
};
struct Packet {
    std::span<const u8> data;
    s64 pts_us{};
    bool keyframe{};
};
using PacketSink = std::function<bool(const Packet&)>;
class H264Encoder {
public:
    virtual ~H264Encoder() = default;
    [[nodiscard]] virtual std::string Name() const = 0;
    [[nodiscard]] virtual bool IsHardware() const = 0;
    virtual bool Open(const EncoderConfig& config, std::string& error) = 0;
    /// Packets are emitted in presentation order with their input timestamps; no B-frames.
    virtual bool Encode(const Nv12Frame& frame, s64 pts_us, const PacketSink& sink,
                        std::string& error) = 0;
    virtual bool Finish(const PacketSink& sink, std::string& error) = 0;
    /// Out-of-band Annex-B SPS/PPS, when supplied by the encoder.
    [[nodiscard]] virtual std::vector<u8> ParameterSets() const { return {}; }
};

} // namespace VideoCore::Recording
