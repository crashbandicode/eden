// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/recording/session.h"

namespace VideoCore::Recording {

std::shared_ptr<Session> Session::Create(const SessionConfig&,
                                         std::vector<std::unique_ptr<H264Encoder>>,
                                         std::string& error) {
    error = "not implemented";
    return nullptr;
}
Session::~Session() { Stop(); }
u32 Session::Width() const { return 0; }
u32 Session::Height() const { return 0; }
std::optional<u32> Session::BeginFrame() { return std::nullopt; }
std::optional<u32> Session::BeginFrameAt(s64) { return std::nullopt; }
void Session::SubmitFrame(u32, u64) {}
void Session::CancelFrame(u32) {}
void Session::CompleteFrames(const std::function<bool(u64)>&,
                             const std::function<FrameView(u32)>&) {}
bool Session::WantsFrames() const { return false; }
u32 Session::PendingFrames() const { return 0; }
void Session::DetachRenderer() {}
void Session::Stop() {}
void Session::StopAt(s64) {}
SessionStats Session::Stats() const { return {}; }

} // namespace VideoCore::Recording
