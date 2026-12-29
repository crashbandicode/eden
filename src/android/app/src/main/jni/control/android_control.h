// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

#include "frontend_common/control/control_room.h"

namespace AndroidControl {
/// Once per presented frame (EmuWindow_Android::OnFrameDisplayed): advances macro recording and playback.
void OnFrameDisplayed();
} // namespace AndroidControl

namespace AndroidP2P {
/// What the room-by-code dialog would show, for room.status/room.code (multiplayer/p2p_jni.cpp).
Control::RoomSnapshot ControlSnapshot();
/// The code field's rule: any entry form the adapter accepts. Nothing is kept or logged.
bool ControlCodeValid(const std::string& code);
} // namespace AndroidP2P
