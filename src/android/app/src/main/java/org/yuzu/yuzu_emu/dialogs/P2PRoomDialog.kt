// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.dialogs

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.res.Configuration
import android.graphics.Typeface
import android.os.Handler
import android.os.Looper
import android.os.PersistableBundle
import android.text.Editable
import android.text.InputType
import android.text.Selection
import android.text.TextWatcher
import android.view.Gravity
import android.view.View
import android.view.inputmethod.EditorInfo
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.yuzu.yuzu_emu.R
import org.yuzu.yuzu_emu.features.settings.model.StringSetting
import org.yuzu.yuzu_emu.network.NetDataValidators
import org.yuzu.yuzu_emu.network.NetPlayManager

/** R675: upper-cases ASCII a-z only; every other character (including non-ASCII, which Char.uppercase would expand) stays. */
internal fun asciiUpperCase(text: String): String {
    val out = StringBuilder(text.length)
    for (ch in text) out.append(if (ch in 'a'..'z') (ch.code - 32).toChar() else ch)
    return out.toString()
}

/** R675: how many characters of [text] before [cursor] are not a separator (space or hyphen). */
internal fun symbolsBefore(text: String, cursor: Int): Int =
    text.take(cursor.coerceIn(0, text.length)).count { it != ' ' && it != '-' }

/** R675: the cursor offset in [shown] ("XXXX-XXXX") after [symbols] symbols, past the hyphen once beyond the fourth. */
internal fun cursorAfterSymbols(shown: String, symbols: Int): Int {
    var seen = 0
    for ((i, ch) in shown.withIndex()) {
        if (seen == symbols) return i
        if (ch != ' ' && ch != '-') seen++
    }
    return shown.length
}

/**
 * Create or join a decentralized two-player room by an 8-character code (XXXX-XXXX). The native side finds the peer over
 * the BitTorrent DHT, punches through both NATs and then joins the ordinary room, so the usual multiplayer
 * screens work once the state reaches "connected".
 */
class P2PRoomDialog(private val context: Context) {
    private val handler = Handler(Looper.getMainLooper())
    private lateinit var status: TextView
    private lateinit var createButton: Button
    private lateinit var joinButton: Button
    private lateinit var codeInput: EditText
    private lateinit var codeRow: LinearLayout
    private lateinit var codeView: TextView
    private lateinit var copyButton: Button
    private lateinit var countdownView: TextView
    private lateinit var scroll: ScrollView

    /** The code on screen ("XXXX-XXXX"), from the last code snapshot; the copy button copies exactly this. */
    private var roomCode = ""

    /** Set while the watcher edits the field itself, so its own edit does not re-enter it. */
    private var editingCode = false

    /**
     * R675: the entry field keeps whatever was typed or pasted (nothing is stripped, truncated or whitelisted);
     * only ASCII a-z become upper case. When the whole text is a complete valid code (the adapter decides) it is
     * rewritten as "XXXX-XXXX" with the cursor kept after the same number of symbols. Otherwise the text is left
     * exactly as typed; Join rejects it with the format error.
     */
    private inner class CodeWatcher : TextWatcher {
        override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
        override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {}
        override fun afterTextChanged(s: Editable) {
            if (editingCode) return
            editingCode = true
            try {
                val typed = s.toString()
                val cursor = Selection.getSelectionEnd(s).coerceIn(0, typed.length)
                var target = asciiUpperCase(typed)
                val bytes = target.toByteArray(Charsets.UTF_8)
                val shown = NetPlayManager.netPlayP2PCodeDisplayOf(bytes)
                bytes.fill(0)
                var newCursor = cursor
                if (shown.isNotEmpty()) {
                    newCursor = cursorAfterSymbols(shown, symbolsBefore(typed, cursor))
                    target = shown
                }
                if (target != typed) {
                    s.replace(0, s.length, target)
                    Selection.setSelection(s, newCursor.coerceIn(0, s.length))
                }
            } finally {
                editingCode = false
            }
        }
    }

    fun show() {
        val pad = (16 * context.resources.displayMetrics.density).toInt()
        val layout = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, 0)
        }
        layout.addView(TextView(context).apply { setText(R.string.multiplayer_p2p_explain) })
        createButton = Button(context).apply { setText(R.string.multiplayer_p2p_create) }
        layout.addView(createButton)
        // R577: the room code with a copy button beside it, shown while a created room waits for its guest.
        codeView = TextView(context).apply {
            textSize = 28f
            setTypeface(typeface, Typeface.BOLD)
            // Route copying through the button so the clip is always marked sensitive.
            setTextIsSelectable(false)
        }
        copyButton = Button(context).apply {
            setText(R.string.multiplayer_p2p_copy)
            contentDescription = context.getString(R.string.multiplayer_p2p_copy_description)
        }
        // R635: the seconds left of a rotating code, under the code like an authenticator app (hidden when the
        // code does not rotate).
        countdownView = TextView(context).apply {
            textSize = 16f
            gravity = Gravity.CENTER_HORIZONTAL
            visibility = View.GONE
        }
        val codeBlock = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            addView(codeView)
            addView(countdownView)
        }
        codeRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            visibility = View.GONE
            addView(codeBlock)
            addView(copyButton, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { marginStart = pad })
        }
        layout.addView(codeRow)
        codeInput = EditText(context).apply {
            setHint(R.string.multiplayer_p2p_code_hint)
            // R675: a text keyboard in capitals with no suggestions. These flags only request IME behaviour (no
            // personalized learning, no autofill); a keyboard may ignore them. No input filter and no length cap:
            // the full edit stays in the field and the adapter judges it.
            inputType = InputType.TYPE_CLASS_TEXT or
                InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS or
                InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS or
                InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
            imeOptions = imeOptions or EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING
            importantForAutofill = View.IMPORTANT_FOR_AUTOFILL_NO
            addTextChangedListener(CodeWatcher())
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
        // Only builds configured with EDEN_P2P_ALLOW_JECH_ONLY=ON lack mainline; say so instead of hiding it.
        if (!NetPlayManager.netPlayP2PMainlineAvailable()) {
            layout.addView(TextView(context).apply {
                setText(R.string.multiplayer_p2p_slow_backend)
                textSize = 12f
                setTypeface(typeface, Typeface.BOLD)
            })
        }

        // R604: in landscape (the in-game menu forces it) the content is taller than the dialog, so it scrolls,
        // and every status change brings the status line into view. The default top/bottom background insets
        // are also trimmed there; they cost a fifth of a landscape phone's height.
        scroll = ScrollView(context).apply {
            isFillViewport = true
            addView(layout)
        }
        val builder = MaterialAlertDialogBuilder(context)
            .setTitle(R.string.multiplayer_p2p)
            .setView(scroll)
            .setNegativeButton(android.R.string.cancel) { _, _ -> }
        if (context.resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE) {
            builder.setBackgroundInsetTop(pad / 2).setBackgroundInsetBottom(pad / 2)
        }
        val dialog = builder.create()
        dialog.setOnDismissListener {
            handler.removeCallbacksAndMessages(null)
            roomCode = ""
            codeView.text = ""
            codeInput.text.clear()
            // Leaves a connected room alone; stops a search that is still running.
            if (NetPlayManager.netPlayP2PState() == 1) {
                NetPlayManager.netPlayP2PCancel()
            }
        }

        val username = StringSetting.WEB_USERNAME.getString()
        createButton.setOnClickListener {
            if (!checkReady(username)) return@setOnClickListener
            NetPlayManager.netPlayP2PSetPrivateDir(context.filesDir?.absolutePath.orEmpty())
            if (!NetPlayManager.netPlayP2PCreate(username)) {
                showStatus(context.getString(R.string.multiplayer_p2p_busy))
                return@setOnClickListener
            }
            copyButton.setText(R.string.multiplayer_p2p_copy)
            codeRow.visibility = View.VISIBLE
            showCode()
            showStatus(context.getString(R.string.multiplayer_p2p_tell))
            setBusy(true)
            poll(dialog, codeLine = context.getString(R.string.multiplayer_p2p_tell), delayMs = 250)
        }
        copyButton.setOnClickListener {
            // The shown "XXXX-XXXX"; the code is never logged.
            val clipboard = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
            if (roomCode.isEmpty()) return@setOnClickListener
            val clip = ClipData.newPlainText(
                context.getString(R.string.multiplayer_p2p_clip_label),
                roomCode
            )
            clip.description.extras = PersistableBundle().apply {
                putBoolean("android.content.extra.IS_SENSITIVE", true)
            }
            clipboard.setPrimaryClip(clip)
            copyButton.setText(R.string.multiplayer_p2p_copied)
            handler.postDelayed({ copyButton.setText(R.string.multiplayer_p2p_copy) }, 1500)
        }
        joinButton.setOnClickListener {
            if (!checkReady(username)) return@setOnClickListener
            // R682: SSC's texts; an empty field asks for the code.
            if (codeInput.text.isBlank()) {
                showStatus(context.getString(R.string.multiplayer_p2p_empty_code))
                return@setOnClickListener
            }
            // R675: the intact text goes to the adapter as bytes; invalid or incomplete text gets the format
            // error before any network work or key derivation.
            val code = codeInput.text.toString().toByteArray(Charsets.UTF_8)
            try {
                if (!NetPlayManager.netPlayP2PCodeValid(code)) {
                    showStatus(context.getString(R.string.multiplayer_p2p_invalid_code))
                    return@setOnClickListener
                }
                NetPlayManager.netPlayP2PSetPrivateDir(context.filesDir?.absolutePath.orEmpty())
                if (!NetPlayManager.netPlayP2PJoin(code, username)) {
                    showStatus(context.getString(R.string.multiplayer_p2p_busy))
                    return@setOnClickListener
                }
            } finally {
                code.fill(0)
            }
            setBusy(true)
            poll(dialog, codeLine = "", delayMs = 500)
        }
        dialog.show()
    }

    private fun checkReady(username: String): Boolean {
        if (!NetDataValidators.username(username)) {
            showStatus(context.getString(R.string.multiplayer_nickname_invalid))
            return false
        }
        return true
    }

    /** Sets the status line; a changed text is scrolled into view (R604: landscape hid failures). */
    private fun showStatus(text: CharSequence) {
        if (status.text.toString() == text.toString()) return
        status.text = text
        status.post {
            // Show the whole status when it fits; otherwise its first line.
            val visible = scroll.height - scroll.paddingTop - scroll.paddingBottom
            var target = if (status.height <= visible) status.bottom - visible else status.top
            // R635: while a created room waits, its code and countdown stay in view above the status.
            if (codeRow.visibility == View.VISIBLE) target = minOf(target, codeRow.top)
            scroll.smoothScrollTo(0, target.coerceAtLeast(0))
        }
    }

    private fun setBusy(busy: Boolean) {
        createButton.isEnabled = !busy
        joinButton.isEnabled = !busy
        codeInput.isEnabled = !busy
    }

    /**
     * R635: renders one code snapshot ("state,seconds,XXXX-XXXX"). The code shown and the code the copy button
     * copies come from the same snapshot; refreshing or no code shows no code and disables copying.
     */
    private fun showCode() {
        val parts = NetPlayManager.netPlayP2PCodeDisplay().split(',')
        val state = parts.getOrNull(0)?.toIntOrNull() ?: 0
        val seconds = parts.getOrNull(1)?.toIntOrNull() ?: 0
        val code = parts.getOrNull(2).orEmpty()
        // R675: the native side sends the adapter's display form "XXXX-XXXX"; it is shown and copied as is.
        if (state == 2 && code.isNotEmpty()) {
            val fresh = code != roomCode
            roomCode = code
            codeView.textSize = 28f
            codeView.text = code
            copyButton.isEnabled = true
            if (seconds > 0) {
                countdownView.text = context.getString(R.string.multiplayer_p2p_countdown, seconds / 60, seconds % 60)
                countdownView.visibility = View.VISIBLE
            } else {
                countdownView.visibility = View.GONE
            }
            if (fresh) NetPlayManager.netPlayP2PMarkCodeShown() // R636: a new code is on screen
            return
        }
        roomCode = ""
        codeView.textSize = 18f
        codeView.text = if (state == 1) context.getString(R.string.multiplayer_p2p_refreshing) else ""
        copyButton.isEnabled = false
        countdownView.visibility = View.GONE
    }

    private fun poll(dialog: androidx.appcompat.app.AlertDialog, codeLine: String, delayMs: Long) {
        handler.postDelayed({
            val state = NetPlayManager.netPlayP2PState()
            val text = NetPlayManager.netPlayP2PStatus()
            if (state == 1 && codeRow.visibility == View.VISIBLE) {
                showCode()
            } else if (state != 1 && state != 2) {
                // The attempt ended: its code is no longer valid. Hidden first, so the status scrolls into view.
                codeRow.visibility = View.GONE
                codeView.text = ""
                countdownView.visibility = View.GONE
                roomCode = ""
                setBusy(false)
            }
            showStatus(if (codeLine.isEmpty()) text else "$codeLine\n\n$text")
            when (state) {
                1 -> poll(dialog, codeLine, delayMs)
                2 -> dialog.dismiss()
            }
        }, delayMs)
    }
}
