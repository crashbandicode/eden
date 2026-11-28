// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QtCore/qnamespace.h>

namespace BorderlessWindow {

/// Whether the host shows a window that has a maximize button maximized. Windows does on
/// small-screen devices, and Qt sizes a maximized frameless window to the work area, so the
/// fullscreen window then leaves the taskbar's strip uncovered.
#ifdef _WIN32
inline constexpr bool HostMaximizesOnShow = true;
#else
inline constexpr bool HostMaximizesOnShow = false;
#endif

/// Window flags of the borderless fullscreen window made from a window with `flags`.
[[nodiscard]] inline Qt::WindowFlags FullscreenFlags(
    Qt::WindowFlags flags, bool host_maximizes_on_show = HostMaximizesOnShow) {
    flags |= Qt::FramelessWindowHint;
    if (host_maximizes_on_show) {
        flags &= ~Qt::WindowFlags{Qt::WindowMaximizeButtonHint};
    }
    return flags;
}

/// Window flags of that window when it leaves fullscreen. Eden's main and render windows have
/// a maximize button, so it comes back where FullscreenFlags took it away.
[[nodiscard]] inline Qt::WindowFlags WindowedFlags(
    Qt::WindowFlags flags, bool host_maximizes_on_show = HostMaximizesOnShow) {
    flags &= ~Qt::WindowFlags{Qt::FramelessWindowHint};
    if (host_maximizes_on_show) {
        flags |= Qt::WindowMaximizeButtonHint;
    }
    return flags;
}

} // namespace BorderlessWindow