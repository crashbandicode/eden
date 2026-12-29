// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.control

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.os.Handler
import android.os.Looper
import android.os.Process
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import org.json.JSONObject
import org.yuzu.yuzu_emu.YuzuApplication
import org.yuzu.yuzu_emu.activities.EmulationActivity
import org.yuzu.yuzu_emu.network.NetPlayManager
import org.yuzu.yuzu_emu.network.P2PRoomActions
import org.yuzu.yuzu_emu.utils.GameHelper
import org.yuzu.yuzu_emu.utils.Log
import org.yuzu.yuzu_emu.utils.NativeConfig

/**
 * Eden's control socket on Android (the desktop's --control-socket, same JSON lines and methods; see
 * CONTROL_PROTOCOL.md). Off unless the activity was started with [EXTRA_SOCKET]: then the native side listens on the
 * abstract socket "eden-control.<nonce>" and accepts only the shell user (adb forward), root and this app.
 * No TCP, nothing exported. The functions below are what the native dispatcher calls; each runs the same code as
 * the button or menu item it stands for, on the main thread.
 */
object ControlBridge {
    const val EXTRA_SOCKET = "dev.eden.control.socket"
    private const val SOCKET_PREFIX = "eden-control."
    private const val MAIN_TIMEOUT_MS = 10_000L

    private val main = Handler(Looper.getMainLooper())

    @Volatile
    private var socketName: String? = null

    /** The running game's menu (pause, resume, exit), registered by the emulation screen while it exists. */
    interface GameMenu {
        fun controlPause()
        fun controlResume()
        fun controlExit()
    }

    @Volatile
    var gameMenu: GameMenu? = null

    @Volatile
    private var currentGamePath = ""

    init {
        System.loadLibrary("yuzu-android")
    }

    /** Starts listening when [intent] asks for it; a second, different request is refused. Never logs the nonce. */
    fun startFromIntent(activity: Activity, intent: Intent?) {
        val nonce = intent?.getStringExtra(EXTRA_SOCKET) ?: return
        intent.removeExtra(EXTRA_SOCKET)
        val name = SOCKET_PREFIX + nonce
        synchronized(this) {
            if (socketName != null) {
                if (socketName != name) Log.warning("[Control] already listening; second request ignored")
                return
            }
            val files = activity.getExternalFilesDir(null)
            val directory = File(files, "control").apply { mkdirs() }
            File(files, "recordings").mkdirs() // recording.start paths live under the files directory
            val error = nativeStart(
                name,
                File(directory, "control.jsonl").absolutePath,
                files?.absolutePath.orEmpty(),
                Process.myUid()
            )
            if (error.isEmpty()) {
                socketName = name
                Log.info("[Control] control socket listening")
            } else {
                Log.warning("[Control] control socket not started: $error")
            }
        }
    }

    private fun <T> onMain(fallback: T, block: () -> T): T {
        if (Looper.myLooper() == Looper.getMainLooper()) return block()
        val result = AtomicReference(fallback)
        val done = CountDownLatch(1)
        main.post {
            try {
                result.set(block())
            } finally {
                done.countDown()
            }
        }
        done.await(MAIN_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        return result.get()
    }

    private val context: Context get() = YuzuApplication.appContext

    // --- game.* ---------------------------------------------------------------------------------------------------

    /** game.load: a game of the library by its path (as listed) or program id; "" when the launch was sent. */
    @JvmStatic
    fun loadGame(path: String): String = onMain("not_ready") {
        if (GameHelper.cachedGameList.isEmpty()) return@onMain "not_ready" // the game list is still loading
        val game = GameHelper.cachedGameList.firstOrNull {
            it.path == path || it.programIdHex.equals(path, ignoreCase = true)
        } ?: return@onMain "invalid_path"
        currentGamePath = game.path
        // As a tap on the game in the list does (GameAdapter: HomeNavigationDirections.actionGlobalEmulationActivity(
        // game, true), a single-top navigation whose arguments EmulationActivity hands to its fragment as "game" and
        // "custom"), here from the application context.
        val launcher = Intent(context, EmulationActivity::class.java)
            .putExtra("game", game)
            .putExtra("custom", true)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
        context.startActivity(launcher)
        ""
    }

    @JvmStatic
    fun gamePath(): String = currentGamePath

    /** game.pause / game.resume / game.stop through the in-game menu's own items; false without a game screen. */
    @JvmStatic
    fun pressGameMenu(action: Int): Boolean = onMain(false) {
        val menu = gameMenu ?: return@onMain false
        when (action) {
            0 -> menu.controlPause()
            1 -> menu.controlResume()
            else -> menu.controlExit()
        }
        true
    }

    /** settings.save: what Eden's settings screens call to persist the global configuration. */
    @JvmStatic
    fun saveSettings(): Boolean = onMain(false) {
        NativeConfig.saveGlobalConfig()
        true
    }

    // --- room.* (P2PRoomActions = the room dialog's buttons) ------------------------------------------------------

    /** Create Room, or New code once the hosted room's code expired; "" when started, else the hold word. */
    @JvmStatic
    fun roomCreate(): String = onMain("busy") {
        if (NetPlayManager.netPlayP2PState() == P2PRoomActions.HOSTING) {
            return@onMain P2PRoomActions.newCode()
        }
        val username = P2PRoomActions.readyUsername("create") ?: return@onMain "nickname"
        P2PRoomActions.create(context, username)
    }

    /** Join with the entry bytes; the caller wipes them. "" when started, else the hold word. */
    @JvmStatic
    fun roomJoin(code: ByteArray): String = onMain("busy") {
        val username = P2PRoomActions.readyUsername("join") ?: return@onMain "nickname"
        P2PRoomActions.join(context, code, username)
    }

    /** Cancel or leave; true while a leave is still finishing. */
    @JvmStatic
    fun roomLeave(): Boolean = onMain(false) { P2PRoomActions.leave() }

    @JvmStatic
    fun roomLeavePending(): Boolean = NetPlayManager.netPlayLeavePending()

    // --- status.applet / applet.respond ----------------------------------------------------------------------------

    private val responders = ConcurrentHashMap<Long, (Boolean, String?) -> String>()
    private val nextToken = AtomicLong(1)

    /** True while the control socket listens; applets register only then (nothing changes for players). */
    val isActive: Boolean get() = socketName != null

    /**
     * An applet on screen: [fields] as the desktop reports them (kind, mode, header, ...), its [actions] ("ok",
     * "cancel") and whether OK takes text. [respond] runs the applet's own OK/Cancel on the main thread and
     * returns "" or a refusal. Returns the token to clear, or 0 when control is off.
     */
    fun showApplet(
        fields: JSONObject,
        actions: List<String>,
        acceptsText: Boolean,
        respond: (cancel: Boolean, text: String?) -> String
    ): Long {
        if (!isActive) return 0
        val token = nextToken.getAndIncrement()
        responders[token] = respond
        nativeAppletShow(token, fields.toString(), actions.toTypedArray(), acceptsText)
        return token
    }

    fun clearApplet(token: Long) {
        if (token == 0L) return
        responders.remove(token)
        nativeAppletClear(token)
    }

    @JvmStatic
    fun appletRespond(token: Long, cancel: Boolean, text: String?): String = onMain("The applet has closed.") {
        responders[token]?.invoke(cancel, text) ?: "The applet has closed."
    }

    // --- native ---------------------------------------------------------------------------------------------------

    @JvmStatic
    private external fun nativeAppletShow(token: Long, fields: String, actions: Array<String>, acceptsText: Boolean)

    @JvmStatic
    private external fun nativeAppletClear(token: Long)

    /** Binds and starts the server; "" on success, else a fixed reason. */
    @JvmStatic
    private external fun nativeStart(socketName: String, logPath: String, filesDir: String, appUid: Int): String

    @JvmStatic
    external fun nativeStop()
}
