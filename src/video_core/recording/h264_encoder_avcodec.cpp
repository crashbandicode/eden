// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" {
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#endif
#include <libavcodec/avcodec.h>
#include <libavcodec/codec.h>
#include <libavcodec/packet.h>
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
}

#include "video_core/recording/h264_encoder.h"
#include "video_core/recording/h264_encoder_avcodec.h"

namespace VideoCore::Recording {
namespace {

struct Candidate {
    const char* name;
    bool hardware;
};

constexpr std::array candidates{
    Candidate{"h264_vaapi", true},
    Candidate{"h264_nvenc", true},
    Candidate{"h264_amf", true},
    Candidate{"libx264", false},
};

bool Fail(std::string& error, std::string_view step, int result) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> text{};
    av_strerror(result, text.data(), text.size());
    error = std::string(step) + ": " + text.data();
    return false;
}

class AvcodecEncoder final : public H264Encoder {
public:
    AvcodecEncoder(const AVCodec* codec_, Candidate candidate_)
        : codec(codec_), candidate(candidate_) {}

    ~AvcodecEncoder() override {
        av_packet_free(&packet);
        av_frame_free(&hardware_frame);
        av_frame_free(&software_frame);
        avcodec_free_context(&context);
        av_buffer_unref(&frames);
        av_buffer_unref(&device);
    }

    std::string Name() const override {
        return std::string("avcodec:") + candidate.name +
               (candidate.hardware ? " (hardware)" : " (software)");
    }

    bool IsHardware() const override {
        return candidate.hardware;
    }

    bool Open(const EncoderConfig& config, std::string& error) override {
        if (config.width == 0 || config.height == 0 || config.fps == 0 ||
            config.width > static_cast<u32>(std::numeric_limits<int>::max()) ||
            config.height > static_cast<u32>(std::numeric_limits<int>::max()) ||
            config.fps > static_cast<u32>(std::numeric_limits<int>::max() / 2)) {
            error = "invalid encoder dimensions or frame rate";
            return false;
        }
        width = config.width;
        height = config.height;
        context = avcodec_alloc_context3(codec);
        software_frame = av_frame_alloc();
        packet = av_packet_alloc();
        if (!context || !software_frame || !packet) {
            return Fail(error, "allocate encoder resources", AVERROR(ENOMEM));
        }
        context->width = static_cast<int>(width);
        context->height = static_cast<int>(height);
        context->time_base = AVRational{1, 1000000};
        context->framerate = AVRational{static_cast<int>(config.fps), 1};
        context->pkt_timebase = context->time_base;
        u64 bitrate;
        if (config.bitrate_kbps != 0) {
            bitrate = static_cast<u64>(config.bitrate_kbps) * 1000;
        } else {
            const u64 pixels = static_cast<u64>(width) * height;
            if (pixels > std::numeric_limits<u64>::max() / config.fps / 13) {
                error = "encoder bitrate is too large";
                return false;
            }
            bitrate = pixels * config.fps * 13 / 100;
        }
        if (bitrate > static_cast<u64>(std::numeric_limits<s64>::max())) {
            error = "encoder bitrate is too large";
            return false;
        }
        context->bit_rate = static_cast<s64>(bitrate);
        context->gop_size = static_cast<int>(config.fps * 2);
        context->max_b_frames = 0;
        context->color_range = AVCOL_RANGE_MPEG;
        context->colorspace = AVCOL_SPC_BT709;
        context->color_primaries = AVCOL_PRI_BT709;
        context->color_trc = AVCOL_TRC_BT709;
        context->pix_fmt = AV_PIX_FMT_NV12;

        const std::string_view name(candidate.name);
        if (name == "h264_vaapi") {
            int result =
                av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0);
            if (result < 0) {
                return Fail(error, "create VAAPI device", result);
            }
            frames = av_hwframe_ctx_alloc(device);
            if (!frames) {
                return Fail(error, "allocate VAAPI frames context", AVERROR(ENOMEM));
            }
            auto* frame_context = reinterpret_cast<AVHWFramesContext*>(frames->data);
            frame_context->format = AV_PIX_FMT_VAAPI;
            frame_context->sw_format = AV_PIX_FMT_NV12;
            frame_context->width = context->width;
            frame_context->height = context->height;
            frame_context->initial_pool_size = 8;
            result = av_hwframe_ctx_init(frames);
            if (result < 0) {
                return Fail(error, "initialize VAAPI frames context", result);
            }
            context->hw_frames_ctx = av_buffer_ref(frames);
            hardware_frame = av_frame_alloc();
            if (!context->hw_frames_ctx || !hardware_frame) {
                return Fail(error, "allocate VAAPI frame", AVERROR(ENOMEM));
            }
            context->pix_fmt = AV_PIX_FMT_VAAPI;
        } else if (name == "h264_nvenc") {
            av_opt_set(context->priv_data, "preset", "p4", 0);
            av_opt_set(context->priv_data, "tune", "ll", 0);
            av_opt_set(context->priv_data, "zerolatency", "1", 0);
        } else if (name == "libx264") {
            av_opt_set(context->priv_data, "preset", "veryfast", 0);
            av_opt_set(context->priv_data, "tune", "zerolatency", 0);
        }

        int result = avcodec_open2(context, codec, nullptr);
        if (result < 0) {
            return Fail(error, "open encoder", result);
        }
        software_frame->format = AV_PIX_FMT_NV12;
        software_frame->width = context->width;
        software_frame->height = context->height;
        result = av_frame_get_buffer(software_frame, 0);
        if (result < 0) {
            return Fail(error, "allocate NV12 frame", result);
        }
        return true;
    }

    bool Encode(const Nv12Frame& frame, s64 pts_us, const PacketSink& sink,
                std::string& error) override {
        if (!frame.y || !frame.uv || frame.y_stride < width || frame.uv_stride < width) {
            error = "invalid NV12 frame";
            return false;
        }
        int result = av_frame_make_writable(software_frame);
        if (result < 0) {
            return Fail(error, "make NV12 frame writable", result);
        }
        for (u32 row = 0; row < height; ++row) {
            std::memcpy(software_frame->data[0] +
                            static_cast<std::size_t>(row) *
                                static_cast<std::size_t>(software_frame->linesize[0]),
                        frame.y + static_cast<std::size_t>(row) * frame.y_stride, width);
        }
        for (u32 row = 0; row < height / 2; ++row) {
            std::memcpy(software_frame->data[1] +
                            static_cast<std::size_t>(row) *
                                static_cast<std::size_t>(software_frame->linesize[1]),
                        frame.uv + static_cast<std::size_t>(row) * frame.uv_stride, width);
        }
        software_frame->pts = pts_us;
        AVFrame* input = software_frame;
        if (hardware_frame) {
            av_frame_unref(hardware_frame);
            result = av_hwframe_get_buffer(frames, hardware_frame, 0);
            if (result < 0) {
                return Fail(error, "allocate VAAPI surface", result);
            }
            result = av_hwframe_transfer_data(hardware_frame, software_frame, 0);
            if (result < 0) {
                return Fail(error, "upload NV12 to VAAPI", result);
            }
            hardware_frame->pts = pts_us;
            input = hardware_frame;
        }
        result = avcodec_send_frame(context, input);
        if (result == AVERROR(EAGAIN)) {
            if (!Receive(sink, error, false)) {
                return false;
            }
            result = avcodec_send_frame(context, input);
        }
        if (result < 0) {
            return Fail(error, "send frame", result);
        }
        return Receive(sink, error, false);
    }

    bool Finish(const PacketSink& sink, std::string& error) override {
        int result = avcodec_send_frame(context, nullptr);
        if (result == AVERROR(EAGAIN)) {
            if (!Receive(sink, error, false)) {
                return false;
            }
            result = avcodec_send_frame(context, nullptr);
        }
        if (result < 0 && result != AVERROR_EOF) {
            return Fail(error, "start encoder drain", result);
        }
        return Receive(sink, error, true);
    }

    std::vector<u8> ParameterSets() const override {
        if (!context || !context->extradata || context->extradata_size < 3) {
            return {};
        }
        const auto* data = context->extradata;
        const bool annex_b =
            data[0] == 0 && data[1] == 0 &&
            (data[2] == 1 || (context->extradata_size >= 4 && data[2] == 0 && data[3] == 1));
        if (!annex_b) {
            return {};
        }
        return {data, data + context->extradata_size};
    }

private:
    bool Receive(const PacketSink& sink, std::string& error, bool draining) {
        for (;;) {
            const int result = avcodec_receive_packet(context, packet);
            if (result == AVERROR_EOF) {
                return true;
            }
            if (result == AVERROR(EAGAIN)) {
                return draining ? Fail(error, "drain encoder", result) : true;
            }
            if (result < 0) {
                return Fail(error, "receive packet", result);
            }
            if (packet->size <= 0 || !packet->data || packet->pts == AV_NOPTS_VALUE) {
                av_packet_unref(packet);
                error = "encoder returned a packet without data or timestamp";
                return false;
            }
            const Packet output{{packet->data, static_cast<std::size_t>(packet->size)},
                                packet->pts,
                                (packet->flags & AV_PKT_FLAG_KEY) != 0};
            const bool accepted = sink(output);
            av_packet_unref(packet);
            if (!accepted) {
                error = "encoded packet was rejected";
                return false;
            }
        }
    }

    const AVCodec* codec;
    Candidate candidate;
    AVCodecContext* context{};
    AVBufferRef* device{};
    AVBufferRef* frames{};
    AVFrame* software_frame{};
    AVFrame* hardware_frame{};
    AVPacket* packet{};
    u32 width{};
    u32 height{};
};

} // namespace

std::vector<std::unique_ptr<H264Encoder>> CreateAvcodecCandidates() {
    std::vector<std::unique_ptr<H264Encoder>> result;
    for (const auto& candidate : candidates) {
        if (const AVCodec* codec = avcodec_find_encoder_by_name(candidate.name)) {
            result.push_back(std::make_unique<AvcodecEncoder>(codec, candidate));
        }
    }
    return result;
}

} // namespace VideoCore::Recording
