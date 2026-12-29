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
from edenctl import ANDROID_PACKAGE, ANDROID_SOCKET_PREFIX, AndroidSeat, Client  # noqa: E402

TRANSPORT = os.environ.get("EDEN_CONTROL_ANDROID_TRANSPORT")
CODE_SHAPE = re.compile(r"(?<![0-9A-Za-z])[0-9A-Z]{4}[- ]?[0-9A-Z]{4}(?![0-9A-Za-z])")
SHARED = ("ping", "schema", "jobs.list", "jobs.get", "room.create", "room.code", "room.join", "room.status",
          "room.leave", "status", "game.load", "game.pause", "game.resume", "game.stop")
CONTROL_LOG = f"/sdcard/Android/data/{ANDROID_PACKAGE}/files/control/control.jsonl"


@unittest.skipUnless(TRANSPORT, "set EDEN_CONTROL_ANDROID_TRANSPORT to an adb transport id")
class AndroidSeatContract(unittest.TestCase):
    def setUp(self):
        self.seat = AndroidSeat(TRANSPORT, os.environ.get("EDEN_ADB", "adb"),
                                int(os.environ.get("EDEN_ADB_PORT", "5037")), seat="contract")
        self.addCleanup(self.seat.stop)

    def shell(self, *args):
        return self.seat.adb("shell", *args)

    def pid(self):
        return self.shell("pidof", ANDROID_PACKAGE).strip()

    def eden_logcat(self):
        pid = self.pid()
        return self.seat.adb("logcat", "-d", f"--pid={pid}") if pid else ""

    def test_off_without_the_start_extra(self):
        self.shell("am", "force-stop", ANDROID_PACKAGE)
        self.shell("am", "start", "-W", "-n", f"{ANDROID_PACKAGE}/org.yuzu.yuzu_emu.ui.main.MainActivity")
        time.sleep(3)
        try:
            table = self.shell("cat", "/proc/net/unix")
        except Exception:  # noqa: BLE001  - some builds deny it to the shell
            self.skipTest("/proc/net/unix is not readable by the shell on this device")
        self.assertNotIn("@" + ANDROID_SOCKET_PREFIX, table)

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
