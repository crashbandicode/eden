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
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.yuzu.yuzu_emu.NativeLibrary
import org.yuzu.yuzu_emu.R
import org.yuzu.yuzu_emu.features.settings.model.StringSetting
import org.yuzu.yuzu_emu.network.NetDataValidators
import org.yuzu.yuzu_emu.network.NetPlayManager
import org.yuzu.yuzu_emu.utils.Log
import org.yuzu.yuzu_emu.utils.NativeConfig

/**
 * The nickname suggested for an empty username from the current Eden user profile's name, as on desktop
 * (Network::P2P::NicknameFromProfileName): only ASCII letters, digits, '.', '_', ' ' and '-' are kept, cut to 20 and
 * trimmed of surrounding spaces; empty when fewer than 4 characters remain.
 */
internal fun nicknameFromProfileName(profileName: String): String {
    val kept = StringBuilder()
    for (ch in profileName) {
        val allowed = ch in 'a'..'z' || ch in 'A'..'Z' || ch in '0'..'9' ||
            ch == '.' || ch == '_' || ch == ' ' || ch == '-'
        if (allowed && !(ch == ' ' && kept.isEmpty())) kept.append(ch)
    }
    val nickname = kept.toString().take(20).trimEnd(' ')
    return if (nickname.length >= 4) nickname else ""
}

/** Upper-cases ASCII a-z only; every other character (including non-ASCII, which Char.uppercase would expand) stays. */
internal fun asciiUpperCase(text: String): String {
    val out = StringBuilder(text.length)
    for (ch in text) out.append(if (ch in 'a'..'z') (ch.code - 32).toChar() else ch)
    return out.toString()
}

/** How many characters of [text] before [cursor] are not a separator (space or hyphen). */
internal fun symbolsBefore(text: String, cursor: Int): Int =
    text.take(cursor.coerceIn(0, text.length)).count { it != ' ' && it != '-' }

/** The cursor offset in [shown] ("XXXX-XXXX") after [symbols] symbols, past the hyphen once beyond the fourth. */
internal fun cursorAfterSymbols(shown: String, symbols: Int): Int {
    var seen = 0
    for ((i, ch) in shown.withIndex()) {
        if (seen == symbols) return i
        if (ch != ' ' && ch != '-') seen++
    }
    return shown.length
}

/**
 * Create or join a decentralized room by an 8-character code (XXXX-XXXX). The native side finds the peer over
 * the BitTorrent DHT, punches through both NATs and then joins the ordinary room, so the usual multiplayer
 * screens work once the state reaches "connected".
 */
class P2PRoomDialog(private val context: Context) {
    private val handler = Handler(Looper.getMainLooper())
    private lateinit var status: TextView
    private lateinit var createButton: Button
    private lateinit var handOverButton: Button
    private lateinit var joinButton: Button
    private lateinit var codeInput: EditText
    private lateinit var codeRow: LinearLayout
    private lateinit var codeView: TextView
    private lateinit var copyButton: Button
    private lateinit var countdownView: TextView
    private lateinit var scroll: ScrollView

    /** The code on screen ("XXXX-XXXX"), from the last code snapshot; the copy button copies exactly this. */
    private var roomCode = ""
    private var roomSeconds = 0

    /** Set while the watcher edits the field itself, so its own edit does not re-enter it. */
    private var editingCode = false

    /**
     * The entry field keeps whatever was typed or pasted (nothing is stripped, truncated or whitelisted);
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
        // Other players a room by code admits: 7 with the multi-member hub, else 1.
        val others = (NetPlayManager.netPlayP2PCapacity() - 1).coerceAtLeast(1)
        val tell = context.resources.getQuantityString(R.plurals.multiplayer_p2p_tell, others)
        layout.addView(TextView(context).apply {
            text = context.resources.getQuantityString(R.plurals.multiplayer_p2p_explain, others, others)
        })
        createButton = Button(context).apply { setText(R.string.multiplayer_p2p_create) }
        layout.addView(createButton)
        // The creator of a room by code with guests may hand the room over before leaving (leaving does the same on
        // its own); SSC's wording.
        handOverButton = Button(context).apply {
            setText(R.string.multiplayer_p2p_hand_over)
            visibility = View.GONE
            setOnClickListener {
                if (NetPlayManager.netPlayP2PHandOver()) visibility = View.GONE
            }
        }
        layout.addView(handOverButton)
        // The room code with a copy button beside it, shown while a created room waits for its guest.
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
        // The seconds left of a rotating code, under the code like an authenticator app (hidden when the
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
            // A text keyboard in capitals with no suggestions. These flags only request IME behaviour (no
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
        // 0.3.2: volunteering, its own item, off by default (name and text from the one native place).
        layout.addView(CheckBox(context).apply {
            text = NetPlayManager.netPlayP2PVolunteerSettingName()
            isChecked = NetPlayManager.volunteeringStored(context)
            isEnabled = NetPlayManager.netPlayP2PVolunteeringAvailable()
            setOnCheckedChangeListener { _, on -> NetPlayManager.setVolunteering(context, on) }
        })
        layout.addView(TextView(context).apply {
            text = NetPlayManager.netPlayP2PVolunteerSettingText()
            textSize = 12f
        })
        layout.addView(TextView(context).apply {
            text = context.resources.getQuantityString(R.plurals.multiplayer_p2p_privacy, others, others)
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

        // In landscape (the in-game menu forces it) the content is taller than the dialog, so it scrolls,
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

        createButton.setOnClickListener {
            if (NetPlayManager.netPlayP2PState() == HOSTING) {
                // "New code": the hosted room asks for a fresh code; its members stay.
                NetPlayManager.netPlayP2PNewCode()
                createButton.isEnabled = false
                return@setOnClickListener
            }
            val username = readyUsername("create") ?: return@setOnClickListener
            NetPlayManager.netPlayP2PSetPrivateDir(context.filesDir?.absolutePath.orEmpty())
            if (!NetPlayManager.netPlayP2PCreate(username)) {
                showStatus(context.getString(R.string.multiplayer_p2p_busy))
                return@setOnClickListener
            }
            copyButton.setText(R.string.multiplayer_p2p_copy)
            codeRow.visibility = View.VISIBLE
            showCode()
            showStatus(tell)
            setBusy(true)
            poll(dialog, codeLine = tell, delayMs = 250)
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
            val username = readyUsername("join") ?: return@setOnClickListener
            // The same texts as SSC; an empty field asks for the code.
            if (codeInput.text.isBlank()) {
                showStatus(context.getString(R.string.multiplayer_p2p_empty_code))
                return@setOnClickListener
            }
            // The intact text goes to the adapter as bytes; invalid or incomplete text gets the format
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
        if (NetPlayManager.netPlayP2PState() == HOSTING) {
            // Opened again while this device hosts a room by code: its code panel.
            copyButton.setText(R.string.multiplayer_p2p_copy)
            codeRow.visibility = View.VISIBLE
            setBusy(true)
            poll(dialog, codeLine = tell, delayMs = 0)
        }
    }

    /**
     * The username for this click (read at click time, so a change in settings counts), or null with the reason in
     * the status line and one log line. An empty username is first filled from the current Eden user profile's name
     * and saved, as desktop does with its empty nickname field.
     */
    private fun readyUsername(action: String): String? {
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
            showStatus(context.getString(R.string.multiplayer_p2p_nickname_needed))
            return null
        }
        return username
    }

    /** Sets the status line; a changed text is scrolled into view (in landscape a new status could be off screen). */
    private fun showStatus(text: CharSequence) {
        if (status.text.toString() == text.toString()) return
        status.text = text
        status.post {
            // Show the whole status when it fits; otherwise its first line.
            val visible = scroll.height - scroll.paddingTop - scroll.paddingBottom
            var target = if (status.height <= visible) status.bottom - visible else status.top
            // While a created room waits, its code and countdown stay in view above the status.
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
     * Renders one code snapshot ("state,seconds,XXXX-XXXX"). The code shown and the code the copy button
     * copies come from the same snapshot; refreshing or no code shows no code and disables copying.
     */
    private fun showCode() {
        val parts = NetPlayManager.netPlayP2PCodeDisplay().split(',')
        val state = parts.getOrNull(0)?.toIntOrNull() ?: 0
        val seconds = parts.getOrNull(1)?.toIntOrNull() ?: 0
        val code = parts.getOrNull(2).orEmpty()
        // The native side sends the adapter's display form "XXXX-XXXX"; it is shown and copied as is.
        if (state == 2 && code.isNotEmpty()) {
            val fresh = code != roomCode
            roomCode = code
            codeView.textSize = 28f
            codeView.text = code
            copyButton.isEnabled = true
            roomSeconds = seconds
            if (seconds > 0 && NetPlayManager.netPlayP2PState() != HOSTING) {
                countdownView.text = context.getString(R.string.multiplayer_p2p_countdown, seconds / 60, seconds % 60)
                countdownView.visibility = View.VISIBLE
            } else {
                countdownView.visibility = View.GONE
            }
            if (fresh) NetPlayManager.netPlayP2PMarkCodeShown() // timing mark: a new code is on screen
            return
        }
        roomCode = ""
        codeView.textSize = 18f
        codeView.text = if (state == 1) context.getString(R.string.multiplayer_p2p_refreshing) else ""
        copyButton.isEnabled = false
        countdownView.visibility = View.GONE
    }

    /** The hosted room's line, as SSC words it, and the "New code" button once its code expired. */
    private fun showHosting() {
        val parts = NetPlayManager.netPlayP2PHubSeats().split(',')
        val members = parts.getOrNull(0)?.toIntOrNull() ?: return
        val capacity = parts.getOrNull(1)?.toIntOrNull() ?: return
        val ended = parts.getOrNull(2) == "1"
        // A handed-over room keeps its members and admits nobody new: no code and no "New code".
        val handedOver = parts.getOrNull(2) == "2"
        createButton.setText(if (ended) R.string.multiplayer_p2p_new_code else R.string.multiplayer_p2p_create)
        createButton.isEnabled = ended
        handOverButton.visibility =
            if (NetPlayManager.netPlayP2PHandOverOffered()) View.VISIBLE else View.GONE
        // A hand-over's line replaces the code line while it applies.
        val handOver = NetPlayManager.netPlayP2PHandOverText()
        if (handOver.isNotEmpty()) {
            showStatus(handOver)
            return
        }
        // SSC's host line: "Room code: XXXX-XXXX · 4:59 · waiting for players", then "· n/8".
        val tail = if (members <= 1) {
            context.getString(R.string.multiplayer_p2p_waiting_players)
        } else {
            context.getString(R.string.multiplayer_p2p_players, members, capacity)
        }
        showStatus(
            when {
                handedOver -> context.getString(R.string.multiplayer_p2p_handed_over_line, tail)
                ended -> context.getString(R.string.multiplayer_p2p_code_expired)
                roomCode.isEmpty() -> context.getString(R.string.multiplayer_p2p_refreshing_line, tail)
                roomSeconds > 0 -> context.getString(
                    R.string.multiplayer_p2p_host_line,
                    roomCode,
                    String.format(java.util.Locale.ROOT, "%d:%02d", roomSeconds / 60, roomSeconds % 60),
                    tail
                )
                else -> context.getString(R.string.multiplayer_p2p_host_line_no_clock, roomCode, tail)
            }
        )
    }

    private fun poll(dialog: androidx.appcompat.app.AlertDialog, codeLine: String, delayMs: Long) {
        handler.postDelayed({
            val state = NetPlayManager.netPlayP2PState()
            val text = NetPlayManager.netPlayP2PStatus()
            if ((state == 1 || state == HOSTING) && codeRow.visibility == View.VISIBLE) {
                showCode()
            } else if (state != 1 && state != 2 && state != HOSTING) {
                // The attempt ended: its code is no longer valid. Hidden first, so the status scrolls into view.
                codeRow.visibility = View.GONE
                codeView.text = ""
                countdownView.visibility = View.GONE
                roomCode = ""
                createButton.setText(R.string.multiplayer_p2p_create)
                handOverButton.visibility = View.GONE
                setBusy(false)
            }
            // A hosted room by code has one status line of its own (showHosting); no flicker between the two.
            if (state == HOSTING) showHosting() else showStatus(if (codeLine.isEmpty()) text else "$codeLine\n\n$text")
            when (state) {
                1, HOSTING -> poll(dialog, codeLine, if (delayMs == 0L) 250 else delayMs)
                2 -> dialog.dismiss()
            }
        }, delayMs)
    }

    private companion object {
        /** netPlayP2PState: this device hosts a room by code and keeps its code panel. */
        const val HOSTING = 4
    }
}
