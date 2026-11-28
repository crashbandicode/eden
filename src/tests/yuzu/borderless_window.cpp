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
        // Nothing else changes, except what the next case is about.
        REQUIRE((fullscreen | Qt::WindowMaximizeButtonHint | Qt::WindowStaysOnBottomHint) ==
                (flags | Qt::FramelessWindowHint | Qt::WindowStaysOnBottomHint));
    }
}

// Qt keeps a window with the stay-on-bottom hint at the bottom of the stacking order whatever
// another program asks. On Windows, where every window shares one desktop, the taskbar and any
// other window were therefore drawn over a fullscreen Eden in control background mode.
TEST_CASE("The fullscreen window is not pinned to the bottom on such a host", "[yuzu]") {
    const Qt::WindowFlags fullscreen = BorderlessWindow::FullscreenFlags(Background, true);
    REQUIRE_FALSE(fullscreen.testFlag(Qt::WindowStaysOnBottomHint));
    REQUIRE(fullscreen.testFlag(Qt::WindowDoesNotAcceptFocus));
    REQUIRE(BorderlessWindow::MayBeRaised(fullscreen, true));
    // The windowed window is pinned again, and only a fullscreen window is ever exempt.
    const Qt::WindowFlags windowed = BorderlessWindow::WindowedFlags(fullscreen, true, true);
    REQUIRE(windowed.testFlag(Qt::WindowStaysOnBottomHint));
    REQUIRE_FALSE(BorderlessWindow::MayBeRaised(windowed, true));
    REQUIRE_FALSE(BorderlessWindow::MayBeRaised(Background, true));
    REQUIRE_FALSE(BorderlessWindow::MayBeRaised(Ordinary, true));
    // Other hosts keep the pin, and nothing is exempt there.
    const Qt::WindowFlags elsewhere = BorderlessWindow::FullscreenFlags(Background, false);
    REQUIRE(elsewhere.testFlag(Qt::WindowStaysOnBottomHint));
    REQUIRE_FALSE(BorderlessWindow::MayBeRaised(elsewhere, false));
    REQUIRE_FALSE(
        BorderlessWindow::MayBeRaised(BorderlessWindow::FullscreenFlags(Ordinary, false), false));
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
            const bool pinned_to_bottom = flags.testFlag(Qt::WindowStaysOnBottomHint);
            REQUIRE(BorderlessWindow::WindowedFlags(fullscreen, pinned_to_bottom,
                                                    host_maximizes_on_show) == flags);
        }
    }
}
// The macro player shows a cue window while a macro plays. On the Ally that window, shown over
// the fullscreen Eden of a film take, brought the taskbar back over the picture.
TEST_CASE("Control background mode shows no macro cue window on such a host", "[yuzu]") {
    REQUIRE_FALSE(BorderlessWindow::ShowsCueWindow(true, true));
    // A person at the window still gets the cue, and other hosts are unchanged.
    REQUIRE(BorderlessWindow::ShowsCueWindow(false, true));
    REQUIRE(BorderlessWindow::ShowsCueWindow(true, false));
    REQUIRE(BorderlessWindow::ShowsCueWindow(false, false));
}
