// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QtCore/qnamespace.h>

namespace BorderlessWindow {

/// Whether the host shows a window that has a maximize button maximized. Windows does on
/// small-screen devices, and Qt sizes a maximized frameless window to the work area, so the
/// fullscreen window then leaves the taskbar's strip uncovered. The same host has one desktop
/// for every window: a fullscreen window pinned to the bottom of the stacking order stays
/// under the taskbar and under every other window.
#ifdef _WIN32
inline constexpr bool HostMaximizesOnShow = true;
#else
inline constexpr bool HostMaximizesOnShow = false;
#endif

/// Window flags of the borderless fullscreen window made from a window with `flags`. On such
/// a host it has no maximize button and is not pinned to the bottom. It is still shown without
/// activation and is not raised: another program, such as a capture tool, may raise it.
[[nodiscard]] inline Qt::WindowFlags FullscreenFlags(
    Qt::WindowFlags flags, bool host_maximizes_on_show = HostMaximizesOnShow) {
    flags |= Qt::FramelessWindowHint;
    if (host_maximizes_on_show) {
        flags &= ~Qt::WindowFlags{Qt::WindowMaximizeButtonHint | Qt::WindowStaysOnBottomHint};
    }
    return flags;
}

/// Window flags of that window when it leaves fullscreen. Eden's main and render windows have
/// a maximize button, so it comes back where FullscreenFlags took it away. `pinned_to_bottom`
/// says whether the windowed window stays at the bottom of the stacking order (control
/// background mode).
[[nodiscard]] inline Qt::WindowFlags WindowedFlags(
    Qt::WindowFlags flags, bool pinned_to_bottom,
    bool host_maximizes_on_show = HostMaximizesOnShow) {
    flags &= ~Qt::WindowFlags{Qt::FramelessWindowHint};
    if (host_maximizes_on_show) {
        flags |= Qt::WindowMaximizeButtonHint;
        if (pinned_to_bottom) {
            flags |= Qt::WindowStaysOnBottomHint;
        }
    }
    return flags;
}

/// Whether a window with `flags` is a fullscreen window that another program may bring above
/// the other windows; control background mode lowers every other window it shows.
[[nodiscard]] inline bool MayBeRaised(Qt::WindowFlags flags,
                                      bool host_maximizes_on_show = HostMaximizesOnShow) {
    return host_maximizes_on_show && flags.testFlag(Qt::FramelessWindowHint) &&
           !flags.testFlag(Qt::WindowStaysOnBottomHint);
}

/// Whether the macro cue window is shown while a macro counts down, records or plays. On such
/// a host a second window shown over the fullscreen window brings the taskbar back over it,
/// and control background mode has nobody at the window to cue.
[[nodiscard]] inline bool ShowsCueWindow(bool background,
                                         bool host_maximizes_on_show = HostMaximizesOnShow) {
    return !(background && host_maximizes_on_show);
}

} // namespace BorderlessWindow