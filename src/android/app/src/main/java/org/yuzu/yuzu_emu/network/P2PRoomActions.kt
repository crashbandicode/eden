// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.network

import android.content.Context
import org.yuzu.yuzu_emu.NativeLibrary
import org.yuzu.yuzu_emu.dialogs.nicknameFromProfileName
import org.yuzu.yuzu_emu.features.settings.model.StringSetting
import org.yuzu.yuzu_emu.utils.Log
import org.yuzu.yuzu_emu.utils.NativeConfig

/**
 * The room-by-code buttons' own work, shared by the room dialog and the control socket (room.*), so a scripted
 * press and a tap run the same code. Each press returns [STARTED] or the hold word the desktop window uses
 * (nickname, busy, invalid_code); the dialog turns a hold into its status line. The code is never logged.
 */
object P2PRoomActions {
    const val STARTED = ""

    /** netPlayP2PState: this device hosts a room by code and keeps its code panel. */
    const val HOSTING = 4

    /**
     * The username for this press (read at press time, so a change in settings counts), or null when the nickname
     * is missing, with one log line. An empty username is first filled from the current Eden user profile's name
     * and saved, as desktop does with its empty nickname field.
     */
    fun readyUsername(action: String): String? {
        var username = StringSetting.WEB_USERNAME.getString()
        if (username.isEmpty()) {
            val uuid = NativeLibrary.getCurrentUser()
            val suggested =
                nicknameFromProfileName(uuid?.let { NativeLibrary.getUserUsername(it) }.orEmpty())
            if (suggested.isNotEmpty()) {
                StringSetting.WEB_USERNAME.setString(suggested)
                NativeConfig.saveGlobalConfig()
                Log.info("[P2P] nickname filled from the user profile")
                username = suggested
            }
        }
        if (!NetDataValidators.username(username)) {
            Log.info("[P2P] $action held: nickname")
            return null
        }
        return username
    }

    /** Create Room (New code while hosting a room whose code expired). */
    fun create(context: Context, username: String): String {
        NetPlayManager.netPlayP2PSetPrivateDir(context.filesDir?.absolutePath.orEmpty())
        return if (NetPlayManager.netPlayP2PCreate(username)) STARTED else "busy"
    }

    /** "New code": the hosted room asks for a fresh code; its members stay. */
    fun newCode(): String {
        NetPlayManager.netPlayP2PNewCode()
        return STARTED
    }

    /** Join with the entry bytes as typed; invalid text is refused before any network work. */
    fun join(context: Context, code: ByteArray, username: String): String {
        if (!NetPlayManager.netPlayP2PCodeValid(code)) {
            return "invalid_code"
        }
        NetPlayManager.netPlayP2PSetPrivateDir(context.filesDir?.absolutePath.orEmpty())
        return if (NetPlayManager.netPlayP2PJoin(code, username)) STARTED else "busy"
    }

    /**
     * Cancel an attempt under way, else Leave (the lobby's Leave button: a room by code with guests is handed over
     * first). Returns true when a leave is still finishing (see NetPlayManager.netPlayLeavePending).
     */
    fun leave(): Boolean {
        if (NetPlayManager.netPlayP2PState() == 1) {
            NetPlayManager.netPlayP2PCancel()
            return false
        }
        if (NetPlayManager.netPlayIsJoined()) {
            return NetPlayManager.netPlayLeaveRoom()
        }
        NetPlayManager.netPlayP2PCancel() // clears a finished attempt, as closing the dialog does
        return false
    }
}
