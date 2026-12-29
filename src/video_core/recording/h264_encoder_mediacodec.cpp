// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// H.264 through the phone's MediaCodec encoder (NDK), fed byte buffers from the session's NV12 frames. Output is
// Annex-B; the codec-config buffer (SPS/PPS) is put in front of the first key frame, where the MP4 writer reads it.

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include "video_core/recording/h264_encoder.h"
#include "video_core/recording/h264_encoder_mediacodec.h"

namespace VideoCore::Recording {

namespace {

constexpr const char* Mime = "video/avc";
constexpr int32_t ColorYuv420SemiPlanar = 21; // NV12
constexpr int32_t ColorYuv420Planar = 19;     // I420
constexpr uint32_t FlagKeyFrame = 1;
constexpr uint32_t FlagCodecConfig = 2;
constexpr uint32_t FlagEndOfStream = 4;
constexpr int64_t InputTimeoutUs = 50'000;
constexpr int64_t DrainTimeoutUs = 20'000;

/// API 28 functions, looked up at run time so the app keeps its lower minimum SDK.
using GetInputFormat = AMediaFormat* (*)(AMediaCodec*);

class MediaCodecEncoder final : public H264Encoder {
public:
    explicit MediaCodecEncoder(bool planar_) : planar{planar_} {}

    ~MediaCodecEncoder() override {
        if (codec) {
            if (started) {
                AMediaCodec_stop(codec);
            }
            AMediaCodec_delete(codec);
        }
    }

    std::string Name() const override {
        return std::string("mediacodec:") + Mime + (planar ? " i420" : " nv12") + " (hardware)";
    }

    bool IsHardware() const override {
        return true;
    }

    bool Open(const EncoderConfig& config, std::string& error) override {
        if (config.width == 0 || config.height == 0 || config.fps == 0 || config.width % 2 != 0 ||
            config.height % 2 != 0 || config.width > 8192 || config.height > 8192) {
            error = "invalid encoder dimensions or frame rate";
            return false;
        }
        width = config.width;
        height = config.height;
        codec = AMediaCodec_createEncoderByType(Mime);
        if (!codec) {
            error = "no H.264 encoder";
            return false;
        }
        u64 bitrate = config.bitrate_kbps != 0 ? static_cast<u64>(config.bitrate_kbps) * 1000
                                               : static_cast<u64>(width) * height * config.fps * 13 / 100;
        bitrate = std::min<u64>(bitrate, static_cast<u64>(std::numeric_limits<int32_t>::max()));
        AMediaFormat* format = AMediaFormat_new();
        AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, Mime);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, static_cast<int32_t>(width));
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, static_cast<int32_t>(height));
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, static_cast<int32_t>(bitrate));
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, static_cast<int32_t>(config.fps));
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 2);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT,
                              planar ? ColorYuv420Planar : ColorYuv420SemiPlanar);
        const auto configured =
            AMediaCodec_configure(codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(format);
        if (configured != AMEDIA_OK) {
            error = std::string("configure ") + (planar ? "I420" : "NV12") + " input failed (" +
                    std::to_string(static_cast<int>(configured)) + ")";
            return false;
        }
        if (AMediaCodec_start(codec) != AMEDIA_OK) {
            error = "start failed";
            return false;
        }
        started = true;
        stride = width;
        slice_height = height;
        if (auto get = reinterpret_cast<GetInputFormat>(dlsym(RTLD_DEFAULT, "AMediaCodec_getInputFormat"))) {
            if (AMediaFormat* input = get(codec)) {
                int32_t value{};
                if (AMediaFormat_getInt32(input, "stride", &value) && value >= static_cast<int32_t>(width)) {
                    stride = static_cast<u32>(value);
                }
                if (AMediaFormat_getInt32(input, "slice-height", &value) && value >= static_cast<int32_t>(height)) {
                    slice_height = static_cast<u32>(value);
                }
                AMediaFormat_delete(input);
            }
        }
        return true;
    }

    bool Encode(const Nv12Frame& frame, s64 pts_us, const PacketSink& sink, std::string& error) override {
        if (!frame.y || !frame.uv || frame.y_stride < width || frame.uv_stride < width) {
            error = "invalid NV12 frame";
            return false;
        }
        // Wait for an input buffer, draining meanwhile. Back-pressure reaches the session, whose full slots count
        // the frames the game renders meanwhile as dropped (status dropped_frames); no frame is skipped here.
        ssize_t index = -1;
        for (int attempt = 0; attempt < 20 && index < 0; ++attempt) { // at most ~1 s
            index = AMediaCodec_dequeueInputBuffer(codec, InputTimeoutUs);
            if (index < 0 && !Drain(sink, error, 0)) {
                return false;
            }
        }
        if (index < 0) {
            error = "encoder stalled";
            return false;
        }
        std::size_t capacity{};
        u8* buffer = AMediaCodec_getInputBuffer(codec, static_cast<std::size_t>(index), &capacity);
        const std::size_t luma = static_cast<std::size_t>(stride) * slice_height;
        const std::size_t needed = luma + luma / 2;
        if (!buffer || capacity < needed) {
            error = "encoder input buffer too small";
            return false;
        }
        for (u32 row = 0; row < height; ++row) {
            std::memcpy(buffer + static_cast<std::size_t>(row) * stride,
                        frame.y + static_cast<std::size_t>(row) * frame.y_stride, width);
        }
        u8* chroma = buffer + luma;
        if (!planar) {
            for (u32 row = 0; row < height / 2; ++row) {
                std::memcpy(chroma + static_cast<std::size_t>(row) * stride,
                            frame.uv + static_cast<std::size_t>(row) * frame.uv_stride, width);
            }
        } else {
            // I420: U plane then V plane, each (stride/2) x (slice_height/2).
            const std::size_t half_stride = stride / 2;
            u8* u_plane = chroma;
            u8* v_plane = chroma + half_stride * (slice_height / 2);
            for (u32 row = 0; row < height / 2; ++row) {
                const u8* source = frame.uv + static_cast<std::size_t>(row) * frame.uv_stride;
                for (u32 column = 0; column < width / 2; ++column) {
                    u_plane[row * half_stride + column] = source[column * 2];
                    v_plane[row * half_stride + column] = source[column * 2 + 1];
                }
            }
        }
        if (AMediaCodec_queueInputBuffer(codec, static_cast<std::size_t>(index), 0, needed,
                                         static_cast<uint64_t>(std::max<s64>(0, pts_us)), 0) != AMEDIA_OK) {
            error = "queue input failed";
            return false;
        }
        return Drain(sink, error, 0);
    }

    bool Finish(const PacketSink& sink, std::string& error) override {
        const ssize_t index = AMediaCodec_dequeueInputBuffer(codec, InputTimeoutUs * 10);
        if (index < 0 ||
            AMediaCodec_queueInputBuffer(codec, static_cast<std::size_t>(index), 0, 0, 0, FlagEndOfStream) !=
                AMEDIA_OK) {
            error = "start encoder drain failed";
            return false;
        }
        for (int round = 0; round < 250 && !ended; ++round) { // at most ~5 s
            if (!Drain(sink, error, DrainTimeoutUs)) {
                return false;
            }
        }
        if (!ended) {
            error = "encoder drain timed out";
            return false;
        }
        return true;
    }

private:
    bool Drain(const PacketSink& sink, std::string& error, int64_t timeout_us) {
        for (;;) {
            AMediaCodecBufferInfo info{};
            const ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, timeout_us);
            if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                return true;
            }
            if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED || index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
                continue;
            }
            if (index < 0) {
                error = "dequeue output failed";
                return false;
            }
            std::size_t capacity{};
            const u8* data = AMediaCodec_getOutputBuffer(codec, static_cast<std::size_t>(index), &capacity);
            const auto flags = static_cast<uint32_t>(info.flags);
            bool accepted = true;
            if (data && info.size > 0 && static_cast<std::size_t>(info.offset + info.size) <= capacity) {
                const u8* bytes = data + info.offset;
                const auto size = static_cast<std::size_t>(info.size);
                if (flags & FlagCodecConfig) {
                    codec_config.assign(bytes, bytes + size);
                } else {
                    const bool keyframe = (flags & FlagKeyFrame) != 0;
                    if (keyframe && !codec_config.empty() && !config_sent) {
                        // SPS/PPS in band in front of the first key frame.
                        joined.assign(codec_config.begin(), codec_config.end());
                        joined.insert(joined.end(), bytes, bytes + size);
                        accepted = sink(Packet{{joined.data(), joined.size()}, info.presentationTimeUs, true});
                        config_sent = true;
                    } else {
                        accepted = sink(Packet{{bytes, size}, info.presentationTimeUs, keyframe});
                    }
                }
            }
            AMediaCodec_releaseOutputBuffer(codec, static_cast<std::size_t>(index), false);
            if (!accepted) {
                error = "encoded packet was rejected";
                return false;
            }
            if (flags & FlagEndOfStream) {
                ended = true;
                return true;
            }
        }
    }

    bool planar;
    AMediaCodec* codec{};
    bool started{};
    bool ended{};
    bool config_sent{};
    u32 width{};
    u32 height{};
    u32 stride{};
    u32 slice_height{};
    std::vector<u8> codec_config;
    std::vector<u8> joined;
};

} // namespace

std::vector<std::unique_ptr<H264Encoder>> CreateMediaCodecCandidates() {
    std::vector<std::unique_ptr<H264Encoder>> result;
    result.push_back(std::make_unique<MediaCodecEncoder>(false)); // NV12 as the session produces it
    result.push_back(std::make_unique<MediaCodecEncoder>(true));  // I420, for encoders without NV12 input
    return result;
}

} // namespace VideoCore::Recording
