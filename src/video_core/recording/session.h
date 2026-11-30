// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "video_core/recording/frame_overlay.h"
#include "video_core/recording/h264_encoder.h"

namespace VideoCore::Recording {

struct FrameView {
    const u8* data{};
    u32 stride{};
    bool bottom_up{};
};
struct SessionConfig {
    std::filesystem::path path;
    u32 width{};
    u32 height{};
    u32 fps{};
    u32 bitrate_kbps{};
};
struct SessionStats {
    enum class State { Recording, Finished, Error } state{};
    u64 frames{};
    u64 dropped_frames{};
    u32 source_width{};
    u32 source_height{};
    s64 elapsed_us{};
    std::string encoder;
    std::string error;
};
class Session {
public:
    static constexpr u32 SLOT_COUNT = 6;
    /// Opens candidates in order on the encoder thread and creates the writer.
    static std::shared_ptr<Session> Create(const SessionConfig& config,
                                           std::vector<std::unique_ptr<H264Encoder>> candidates,
                                           std::string& error);
    ~Session();
    [[nodiscard]] u32 Width() const;
    [[nodiscard]] u32 Height() const;
    /// Render thread: pace and reserve a slot, or count a drop when none is free.
    std::optional<u32> BeginFrame();
    std::optional<u32> BeginFrameAt(s64 t_us);
    /// Submit the queued GPU readback ticket, or cancel an unsubmitted slot.
    void SubmitFrame(u32 slot, u64 ticket, u32 source_width, u32 source_height);
    void CancelFrame(u32 slot);
    /// GUI thread: publish the most recently captured software-keyboard overlay.
    void SetOverlay(std::shared_ptr<const FrameOverlay> overlay);
    /// Render thread: complete ready tickets oldest first without blocking.
    void CompleteFrames(const std::function<bool(u64)>& is_done,
                        const std::function<FrameView(u32)>& view_of);
    [[nodiscard]] bool WantsFrames() const;
    [[nodiscard]] u32 PendingFrames() const;
    /// Number of currently free capture slots, for a single render-thread producer.
    [[nodiscard]] u32 AvailableSlots() const;
    /// Normal presentation: defer retirement if any readback or worker still owns a slot.
    [[nodiscard]] bool TryDetachRenderer();
    /// Waits until slot memory is no longer held and prevents further captures.
    void DetachRenderer();
    /// Waits up to 250 ms for GPU completions, abandons remaining slots, drains and joins.
    void Stop();
    void StopAt(s64 t_us);
    [[nodiscard]] SessionStats Stats() const;

private:
    explicit Session(const SessionConfig& config);
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace VideoCore::Recording
