// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.control

import android.app.Activity
import android.content.Intent
import android.os.Bundle
import org.yuzu.yuzu_emu.ui.main.MainActivity

/**
 * The only way to turn on scripted control: `adb shell am start -n <package>/org.yuzu.yuzu_emu.control.
 * ControlLaunchActivity --es dev.eden.control.socket <nonce>`. The manifest guards this activity with
 * android.permission.DUMP, which the adb shell holds and apps from the store cannot, so no other app can start it.
 * Eden's ordinary entry points ignore the extra. It starts the control socket, opens Eden's main screen and
 * closes itself without drawing.
 */
class ControlLaunchActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        ControlBridge.startFromIntent(this, intent)
        startActivity(Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        finish()
    }
}
