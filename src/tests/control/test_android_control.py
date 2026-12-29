# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Contract tests against a real Eden Android seat over adb (tools/edenctl.py --android).

Opt-in: EDEN_CONTROL_ANDROID_TRANSPORT=<adb transport id> [EDEN_ADB=adb] [EDEN_ADB_PORT=5037]. The room test makes a
real room by code and needs EDEN_CONTROL_ANDROID_ROOM=1. Only Eden's own process, files and log lines are read;
nothing is printed from adb (its output can name the device), and no code is ever printed.
"""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
import unittest

TOOLS = Path(__file__).resolve().parents[3] / "tools"
sys.path.insert(0, str(TOOLS))
from edenctl import ANDROID_PACKAGE as DEFAULT_PACKAGE, ANDROID_SOCKET_PREFIX, AndroidSeat, Client  # noqa: E402

ANDROID_PACKAGE = os.environ.get("EDEN_ANDROID_PACKAGE", DEFAULT_PACKAGE)

TRANSPORT = os.environ.get("EDEN_CONTROL_ANDROID_TRANSPORT")
CODE_SHAPE = re.compile(r"(?<![0-9A-Za-z])[0-9A-Z]{4}[- ]?[0-9A-Z]{4}(?![0-9A-Za-z])")
SHARED = ("ping", "schema", "jobs.list", "jobs.get", "room.create", "room.code", "room.join", "room.status",
          "room.leave", "status", "game.load", "game.pause", "game.resume", "game.stop")
CONTROL_LOG = f"/sdcard/Android/data/{ANDROID_PACKAGE}/files/control/control.jsonl"


ANDROID_SOURCE = Path(__file__).resolve().parents[2] / "android" / "app" / "src" / "main"


class AndroidOffByDefaultSource(unittest.TestCase):
    """Source contract (no phone): a release build cannot be switched on by another app."""

    def test_only_the_guarded_activity_turns_control_on(self):
        callers = [path.relative_to(ANDROID_SOURCE).as_posix() for path in (ANDROID_SOURCE / "java").rglob("*.kt")
                   if "ControlBridge.startFromIntent(" in path.read_text(encoding="utf-8")]
        self.assertEqual(callers, ["java/org/yuzu/yuzu_emu/control/ControlLaunchActivity.kt"])

    def test_guarded_activity_needs_dump_and_has_no_filter(self):
        manifest = (ANDROID_SOURCE / "AndroidManifest.xml").read_text(encoding="utf-8")
        start = manifest.index('android:name="org.yuzu.yuzu_emu.control.ControlLaunchActivity"')
        element = manifest[manifest.rindex("<activity", 0, start):]
        element = element[:element.index(">") + 1]
        self.assertIn('android:permission="android.permission.DUMP"', element)
        self.assertTrue(element.rstrip().endswith("/>"), "the launch activity must have no intent filter")

    def test_native_server_starts_only_from_the_bridge(self):
        native = (ANDROID_SOURCE / "jni").rglob("*.cpp")
        starters = [p.name for p in native if "PosixServer" in p.read_text(encoding="utf-8")]
        self.assertEqual(starters, ["android_control.cpp"])
        bridge = (ANDROID_SOURCE / "java/org/yuzu/yuzu_emu/control/ControlBridge.kt").read_text(encoding="utf-8")
        self.assertEqual(bridge.count("nativeStart("), 2)  # its declaration and the one call in startFromIntent


@unittest.skipUnless(TRANSPORT, "set EDEN_CONTROL_ANDROID_TRANSPORT to an adb transport id")
class AndroidSeatContract(unittest.TestCase):
    def setUp(self):
        self.seat = AndroidSeat(TRANSPORT, os.environ.get("EDEN_ADB", "adb"),
                                int(os.environ.get("EDEN_ADB_PORT", "5037")), package=ANDROID_PACKAGE, seat="contract")
        self.addCleanup(self.seat.stop)

    def shell(self, *args):
        return self.seat.adb("shell", *args)

    def pid(self):
        return self.shell("pidof", ANDROID_PACKAGE).strip()

    def eden_logcat(self):
        pid = self.pid()
        return self.seat.adb("logcat", "-d", f"--pid={pid}") if pid else ""

    def control_sockets(self):
        try:
            table = self.shell("cat", "/proc/net/unix")
        except Exception:  # noqa: BLE001  - some builds deny it to the shell
            self.skipTest("/proc/net/unix is not readable by the shell on this device")
        return [line for line in table.splitlines() if "@" + ANDROID_SOCKET_PREFIX in line]

    def test_player_start_has_no_control_socket(self):
        """Started as a player starts it (launcher entry): no control socket at all."""
        self.shell("am", "force-stop", ANDROID_PACKAGE)
        self.shell("am", "start", "-W", "-a", "android.intent.action.MAIN", "-c", "android.intent.category.LAUNCHER",
                   "-n", f"{ANDROID_PACKAGE}/org.yuzu.yuzu_emu.ui.main.MainActivity")
        time.sleep(3)
        self.assertEqual(self.control_sockets(), [])

    def test_ordinary_entry_ignores_the_extra(self):
        """The extra on Eden's ordinary (exported) entry points does nothing: only the DUMP-guarded one listens."""
        self.shell("am", "force-stop", ANDROID_PACKAGE)
        self.shell("am", "start", "-W", "-n", f"{ANDROID_PACKAGE}/org.yuzu.yuzu_emu.ui.main.MainActivity",
                   "--es", "dev.eden.control.socket", "ignoredprobe")
        time.sleep(3)
        self.assertEqual(self.control_sockets(), [])

    def test_launch_activity_requires_dump(self):
        """What keeps other apps out, as the installed package declares it."""
        dump = self.shell("dumpsys", "package", ANDROID_PACKAGE)
        block = dump[dump.index("ControlLaunchActivity"):][:2000] if "ControlLaunchActivity" in dump else ""
        self.assertIn("ControlLaunchActivity", dump)
        self.assertIn("android.permission.DUMP", block)

    def test_start_ping_schema_status_stop(self):
        started = self.seat.start()
        self.assertTrue(started["ok"])
        client = Client(self.seat.endpoint(), 5)
        ping = client.request("ping")["result"]
        self.assertEqual((ping["protocol"], ping["platform"]), (1, "android"))
        schema = client.request("schema")["result"]
        for method in SHARED:
            self.assertIn(method, schema["methods"])
        status = client.request("status")["result"]
        for key in ("ready", "powered_on", "running", "loading_complete", "game_fps", "program_id", "applet"):
            self.assertIn(key, status)
        self.assertEqual(client.request("room.status")["result"]["role"], "none")
        stopped = self.seat.stop()
        self.assertTrue(stopped["result"]["force_stopped"])

    @unittest.skipUnless(os.environ.get("EDEN_CONTROL_ANDROID_ROOM") == "1", "real room: EDEN_CONTROL_ANDROID_ROOM=1")
    def test_room_code_never_in_logcat_or_control_log(self):
        self.seat.start()
        client = Client(self.seat.endpoint(), 5)
        job = client.request("room.create")["result"]["job"]
        deadline = time.monotonic() + 60
        code = None
        while time.monotonic() < deadline and not code:
            client.request("jobs.get", {"job": job})
            reply = client.request("room.code")
            if reply.get("ok"):
                code = reply["result"]["code"]
            time.sleep(0.5)
        self.assertIsNotNone(code, "no code within 60 s")
        leave = client.request("room.leave")["result"]["job"]
        time.sleep(2)
        client.request("jobs.get", {"job": leave})
        logcat = self.eden_logcat()
        control_log = self.shell("cat", CONTROL_LOG)
        compact = code.replace("-", "")
        for where, text in (("logcat", logcat), ("control log", control_log)):
            # Booleans only: a failing assertNotIn would print the code.
            self.assertFalse(code in text or compact in text, f"the room code appears in the {where}")
        for line in control_log.splitlines():
            entry = json.loads(line)
            if str(entry.get("method", "")).startswith("room."):
                self.assertTrue(set(entry) == {"event", "id", "method", "time", "elapsed_ms"},
                                "a room.* log line carries more than its method")


if __name__ == "__main__":
    unittest.main()
