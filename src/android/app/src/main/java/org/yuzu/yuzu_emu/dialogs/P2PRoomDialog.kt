// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.dialogs

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.view.Gravity
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.TextView
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.yuzu.yuzu_emu.R
import org.yuzu.yuzu_emu.features.settings.model.StringSetting
import org.yuzu.yuzu_emu.network.NetDataValidators
import org.yuzu.yuzu_emu.network.NetPlayManager

/**
 * Create or join a decentralized two-player room by eight-digit code. The native side finds the peer over
 * the BitTorrent DHT, punches through both NATs and then joins the ordinary room, so the usual multiplayer
 * screens work once the state reaches "connected".
 */
class P2PRoomDialog(private val context: Context) {
    private val handler = Handler(Looper.getMainLooper())
    private lateinit var status: TextView
    private lateinit var createButton: Button
    private lateinit var joinButton: Button
    private lateinit var codeInput: EditText

    fun show() {
        val pad = (16 * context.resources.displayMetrics.density).toInt()
        val layout = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, 0)
        }
        layout.addView(TextView(context).apply { setText(R.string.multiplayer_p2p_explain) })
        createButton = Button(context).apply { setText(R.string.multiplayer_p2p_create) }
        layout.addView(createButton)
        codeInput = EditText(context).apply {
            setHint(R.string.multiplayer_p2p_code_hint)
            inputType = InputType.TYPE_CLASS_NUMBER
        }
        layout.addView(codeInput)
        joinButton = Button(context).apply { setText(R.string.multiplayer_p2p_join) }
        layout.addView(joinButton)
        status = TextView(context).apply {
            gravity = Gravity.CENTER_HORIZONTAL
            setPadding(0, pad / 2, 0, pad / 2)
            setTextIsSelectable(true)
        }
        layout.addView(status)
        layout.addView(TextView(context).apply {
            setText(R.string.multiplayer_p2p_privacy)
            textSize = 12f
        })

        val dialog = MaterialAlertDialogBuilder(context)
            .setTitle(R.string.multiplayer_p2p)
            .setView(layout)
            .setNegativeButton(android.R.string.cancel) { _, _ -> }
            .create()
        dialog.setOnDismissListener {
            handler.removeCallbacksAndMessages(null)
            // Leaves a connected room alone; stops a search that is still running.
            if (NetPlayManager.netPlayP2PState() == 1) {
                NetPlayManager.netPlayP2PCancel()
            }
        }

        val username = StringSetting.WEB_USERNAME.getString()
        createButton.setOnClickListener {
            if (!checkReady(username)) return@setOnClickListener
            val code = NetPlayManager.netPlayP2PCreate(username)
            if (code.isEmpty()) {
                status.setText(R.string.multiplayer_p2p_busy)
                return@setOnClickListener
            }
            status.text = context.getString(
                R.string.multiplayer_p2p_code_is,
                code.substring(0, 4) + " " + code.substring(4)
            )
            setBusy(true)
            poll(dialog, codeLine = status.text.toString())
        }
        joinButton.setOnClickListener {
            if (!checkReady(username)) return@setOnClickListener
            val code = codeInput.text.toString().filter { it.isDigit() }
            if (code.length != 8) {
                status.setText(R.string.multiplayer_p2p_invalid_code)
                return@setOnClickListener
            }
            if (!NetPlayManager.netPlayP2PJoin(code, username)) {
                status.setText(R.string.multiplayer_p2p_busy)
                return@setOnClickListener
            }
            setBusy(true)
            poll(dialog, codeLine = "")
        }
        dialog.show()
    }

    private fun checkReady(username: String): Boolean {
        if (!NetDataValidators.username(username)) {
            status.setText(R.string.multiplayer_nickname_invalid)
            return false
        }
        return true
    }

    private fun setBusy(busy: Boolean) {
        createButton.isEnabled = !busy
        joinButton.isEnabled = !busy
        codeInput.isEnabled = !busy
    }

    private fun poll(dialog: androidx.appcompat.app.AlertDialog, codeLine: String) {
        handler.postDelayed({
            val state = NetPlayManager.netPlayP2PState()
            val text = NetPlayManager.netPlayP2PStatus()
            status.text = if (codeLine.isEmpty()) text else "$codeLine\n\n$text"
            when (state) {
                1 -> poll(dialog, codeLine)
                2 -> dialog.dismiss()
                else -> setBusy(false)
            }
        }, 500)
    }
}
