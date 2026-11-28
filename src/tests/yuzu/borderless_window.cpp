// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "yuzu/borderless_window.h"

namespace {

// What Qt gives an ordinary top-level window, and what control background mode adds to it.
const Qt::WindowFlags Ordinary = Qt::Window | Qt::WindowTitleHint | Qt::WindowSystemMenuHint |
                                 Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint;
const Qt::WindowFlags Background =
    Ordinary | Qt::WindowDoesNotAcceptFocus | Qt::WindowStaysOnBottomHint;

} // Anonymous namespace

// On the Ally, Windows showed the frameless window maximized because it still had a maximize
// button, and Qt then sized it to the work area: the taskbar's strip stayed in every capture.
TEST_CASE("The fullscreen window has no maximize button where the host maximizes on show",
          "[yuzu]") {
    for (const Qt::WindowFlags flags : {Ordinary, Background}) {
        const Qt::WindowFlags fullscreen = BorderlessWindow::FullscreenFlags(flags, true);
        REQUIRE(fullscreen.testFlag(Qt::FramelessWindowHint));
        REQUIRE_FALSE(fullscreen.testFlag(Qt::WindowMaximizeButtonHint));
        // Nothing else changes.
        REQUIRE((fullscreen | Qt::WindowMaximizeButtonHint) == (flags | Qt::FramelessWindowHint));
    }
}

TEST_CASE("The fullscreen window keeps its buttons on other hosts", "[yuzu]") {
    for (const Qt::WindowFlags flags : {Ordinary, Background}) {
        REQUIRE(BorderlessWindow::FullscreenFlags(flags, false) ==
                (flags | Qt::FramelessWindowHint));
    }
}

TEST_CASE("Leaving fullscreen gives the window its flags back", "[yuzu]") {
    for (const bool host_maximizes_on_show : {false, true}) {
        for (const Qt::WindowFlags flags : {Ordinary, Background}) {
            const Qt::WindowFlags fullscreen =
                BorderlessWindow::FullscreenFlags(flags, host_maximizes_on_show);
            REQUIRE(BorderlessWindow::WindowedFlags(fullscreen, host_maximizes_on_show) == flags);
        }
    }
}