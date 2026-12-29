# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""The Android frontend's control stack (shared src/frontend_common/control) on Linux, against the desktop's contract.

EDEN_CONTROL_POSIX_FIXTURE selects the built fixture (tests/control/posix). The room tests are the desktop's own
(test_control.LiveControl), run unchanged against this server, so the two frontends cannot drift apart; the rest
covers what only the POSIX server has: the abstract socket, the peer uid check and its limits.
"""

import json
import os
from pathlib import Path
import re
import secrets
import socket
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_control as desktop  # noqa: E402  (module import: its TestCases are not collected here)

SOURCE = Path(__file__).resolve().parents[2]

# The desktop room tests that need no Qt widget (ui.tree, ui.set) run here as they are.
SHARED = {
    "test_room_schema_and_status_shape",
    "test_room_methods_wait_for_the_frontend",
    "test_room_create_code_status_new_code_and_leave",
    "test_room_code_only_for_the_creator",
    "test_room_join_refuses_invalid_codes_at_once",
    "test_room_join_takes_the_entry_forms_the_field_takes",
    "test_room_refusals_from_the_button_path",
    "test_edenctl_room_join_reads_the_code_from_stdin",
}


def abstract(name):
    return "\0" + name[1:]


@unittest.skipIf(os.name == "nt" or not os.environ.get("EDEN_CONTROL_POSIX_FIXTURE"),
                 "set EDEN_CONTROL_POSIX_FIXTURE (Linux)")
class PosixControl(desktop.LiveControl):
    """The shared server with the fixture room; desktop.LiveControl's helpers and room tests."""

    allow_uids = None  # None: the fixture's default, the caller's own uid

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="eden-control-posix-")
        self.root = Path(self.directory.name)
        self.path = "@eden-control.test-" + secrets.token_hex(8)
        self.stderr = (self.root / "stderr").open("wb")
        command = [os.environ["EDEN_CONTROL_POSIX_FIXTURE"], "--control-socket", self.path,
                   "--control-log", str(self.root / "control.jsonl")]
        for uid in self.allow_uids or ():
            command += ["--allow-uid", str(uid)]
        self.process = subprocess.Popen(command, env=desktop.FIXTURE_ENV, stdout=self.stderr, stderr=subprocess.STDOUT)
        self.addCleanup(self.cleanup)
        self.client = desktop.Client(self.path, timeout=2)
        if self.allow_uids is None:
            self.until(lambda: self.client.request("ping")["ok"])
        else:
            self.until(lambda: self.listening())

    def listening(self):
        with open("/proc/net/unix", encoding="utf-8") as table:
            return any(line.rstrip().endswith("@" + self.path[1:]) for line in table)

    def log_entries(self):
        text = (self.root / "control.jsonl").read_text(encoding="utf-8")
        return text, [json.loads(line) for line in text.splitlines()]

    # --- what only the POSIX server has -----------------------------------------------------------------------------

    def test_schema_is_the_shared_one(self):
        schema = self.call("schema")
        self.assertEqual(schema["platform"], "fixture")
        for method in ("ping", "schema", "jobs.list", "jobs.get", *desktop.ROOM_METHODS, "status"):
            self.assertIn(method, schema["methods"])
        self.assertEqual(self.call("ping")["platform"], "fixture")

    def test_room_texts_match_the_desktop_server(self):
        """The shared room.* and jobs.get descriptions are the desktop's, word for word (drift check on source)."""
        source = (SOURCE / "yuzu" / "control_server.cpp").read_text(encoding="utf-8")
        params = self.call("schema")["params"]
        for method in (*desktop.ROOM_METHODS, "jobs.get"):
            match = re.search(r'\{QStringLiteral\("' + re.escape(method) + r'"\), QStringLiteral\("((?:[^"\\]|\\.)*)"\)\}',
                              source)
            self.assertIsNotNone(match, method)
            self.assertEqual(params[method], match.group(1).replace('\\"', '"'), method)
        desktop_errors = set(re.findall(r'QStringLiteral\("([a-z_]+)"\)', source[source.index('QStringLiteral("errors")'):
                                                                                   source.index('QStringLiteral("limits")')]))
        for code in ("invalid_code", "in_room", "no_code", "no_interface", "nickname_required", "lan_online",
                     "closing", "already_hosting", "handed_over", "refused", "busy", "not_ready", "unknown_job"):
            self.assertIn(code, desktop_errors)
            self.assertIn(code, self.call("schema")["errors"])

    def test_envelope_errors_match_the_desktop(self):
        with self.raw() as connection:
            connection.send(b"not json\n")
            self.assertEqual(json.loads(connection.readline())["error"]["code"], "invalid_json")
            connection.send(b'{"id":[1],"method":"ping"}\n')
            reply = json.loads(connection.readline())
            self.assertEqual((reply["error"]["code"], reply["id"]), ("invalid_request", [1]))
            connection.send(b'{"id":7,"method":"ping","params":[]}\n')
            self.assertEqual(json.loads(connection.readline())["error"]["code"], "invalid_request")
            connection.send(b'{"method":"ping"}\n')
            self.assertNotIn("id", json.loads(connection.readline()))
            connection.send(b'{"id":"x","method":"no.such"}\n')
            self.assertEqual(json.loads(connection.readline())["error"]["code"], "unknown_method")
        with self.raw() as connection:
            connection.send(b"x" * (1024 * 1024 + 1))
            self.assertEqual(json.loads(connection.readline())["error"]["code"], "request_too_large")

    def test_idle_connection_is_closed(self):
        with self.raw(timeout=5) as connection:
            started = time.monotonic()
            self.assertEqual(connection.sock.recv(1), b"")
            self.assertLess(time.monotonic() - started, 4)

    def test_name_in_use_is_refused(self):
        second = subprocess.run([os.environ["EDEN_CONTROL_POSIX_FIXTURE"], "--control-socket", self.path],
                                capture_output=True, text=True, timeout=10)
        self.assertNotEqual(second.returncode, 0)
        self.assertIn("in use", second.stderr)
        self.assertTrue(self.call("ping")["ready"])  # the first server is untouched

    def test_room_code_never_in_log_or_errors(self):
        self.job("room.create")
        self.assertEqual(self.call("room.code")["code"], desktop.FIXTURE_CODE)
        self.job("room.leave")
        self.job("room.join", code=desktop.FIXTURE_CODE)
        self.error("room.join", code="K7QM-4XRU")
        self.error("room.join", code=desktop.FIXTURE_CODE, target=desktop.FIXTURE_CODE)
        self.assertEqual(desktop.code_shaped_strings(self.call("jobs.list")), [])
        self.assertEqual(desktop.code_shaped_strings(self.room_status()), [])
        self.job("room.leave")
        text, entries = self.log_entries()
        self.assertFalse(desktop.code_shaped(text))
        rooms = [e for e in entries if str(e.get("method", "")).startswith("room.")]
        self.assertGreaterEqual(len(rooms), 6)
        self.assertTrue(all(set(e) == {"event", "id", "method", "time", "elapsed_ms"} for e in rooms), rooms)

    def test_log_is_owner_only(self):
        self.call("ping")
        self.assertEqual((self.root / "control.jsonl").stat().st_mode & 0o777, 0o600)

    def test_recording_rules_match_the_desktop(self):
        """recording.start's checks are the desktop's: every refusal text is one of recording_request.h's."""
        source = (SOURCE / "yuzu" / "recording_request.h").read_text(encoding="utf-8")
        desktop_texts = {text.replace('\\"', '"') for text in re.findall(r'QStringLiteral\("((?:[^"\\]|\\.)*)"\)', source)}
        for params in ({}, {"path": "relative.gif"}, {"path": "/x/clip.mp4"}, {"format": "webm", "path": "/x/a.gif"},
                       {"format": "mp4", "path": "/x/a.mp4", "fps": 61}, {"path": "/x/a.gif", "fps": 31},
                       {"format": "mp4", "path": "/x/a.mp4", "width": 161}, {"path": "/x/a.gif", "width": 1281},
                       {"format": "mp4", "path": "/x/a.mp4", "duration_ms": 600001},
                       {"path": "/x/a.gif", "duration_ms": 99}, {"path": "/x/a.gif", "bitrate_kbps": 1000},
                       {"format": "mp4", "path": "/x/a.mp4", "bitrate_kbps": 499}):
            error = self.error("recording.start", **params)
            self.assertEqual(error["code"], "recording_failed", params)
            self.assertIn(error["message"], desktop_texts, params)

    def test_recording_take_id_is_echoed(self):
        started = self.call("recording.start", format="mp4", path="/x/take.mp4", take_id="take-x1.r2")
        self.assertEqual((started["take_id"], started["state"], started["format"]), ("take-x1.r2", "recording", "mp4"))
        for key in ("frames", "dropped_frames", "elapsed_ms", "encoder", "error", "source_width", "source_height"):
            self.assertIn(key, started)
        self.assertEqual(self.call("recording.status")["take_id"], "take-x1.r2")
        self.assertEqual(self.call("recording.stop")["state"], "finished")
        for bad in ("", "a b", "x" * 65, 7, "../x"):
            self.assertEqual(self.error("recording.start", format="mp4", path="/x/t.mp4", take_id=bad)["code"],
                             "recording_failed")

    def macro_document(self):
        motion = [{"delta_us": 10000, "gyro": [0, 0.25, -0.5], "accel": [0, 0, -1]},
                  {"delta_us": 16666, "gyro": [0, 0, 0], "accel": [0.125, 0, -1]}]
        return {"format": "eden-input-macro", "version": 1, "name": "Ready press", "game_id": "01006A800016E000",
                "player": 0, "duration_frames": 90, "bindings": {"keyboard": "", "gamepad": ""},
                "parent": {"name": "", "marker": ""}, "markers": [{"name": "Marker1", "frame": 30}],
                "events": [{"frame": 0, "buttons": 0, "sticks": [0, 0, 0, 0], "triggers": [0, 0], "motion": motion},
                           {"frame": 30, "buttons": 1024, "sticks": [0.5, -1, 0, 0.75], "triggers": [0, 1],
                            "motion": motion}]}

    def test_macro_codec_round_trips_a_desktop_file(self):
        """The shared codec reads the desktop's format and writes it back unchanged (the desktop moves onto it later)."""
        source, out = self.root / "in.edenmacro.json", self.root / "out.edenmacro.json"
        source.write_text(json.dumps(self.macro_document()), encoding="utf-8")
        self.assertEqual(self.call("fixture.macro_roundtrip", path=str(source), out=str(out)),
                         {"events": 2, "markers": 1})
        self.assertEqual(json.loads(out.read_text(encoding="utf-8")), self.macro_document())
        # No overwrite, as the desktop's Save.
        self.assertEqual(self.error("fixture.macro_roundtrip", path=str(source), out=str(out))["message"],
                         "The destination already exists.")

    def test_macro_codec_texts_are_the_desktop_ones(self):
        desktop_source = (SOURCE / "yuzu" / "macro_file.cpp").read_text(encoding="utf-8")
        # (change, text the shared codec reports, the desktop source fragment it comes from)
        for change, expected, fragment in (
                (lambda d: d["events"][0].update(frame=1), "the first event must be at frame 0",
                 "the first event must be at frame 0"),
                (lambda d: d.update(player=10), "player must be an integer in [0, 9]", "must be an integer in [%1, %2]"),
                (lambda d: d["events"][1].update(frame=90), "frame is not before duration_frames",
                 "frame is not before duration_frames"),
                (lambda d: d.update(extra=1), "unknown key \"extra\"", "unknown key \\\"%1\\\""),
                (lambda d: d["markers"].append({"name": "Marker1", "frame": 1}), "duplicate marker name",
                 "duplicate marker name")):
            document = self.macro_document()
            change(document)
            path = self.root / "bad.edenmacro.json"
            path.write_text(json.dumps(document), encoding="utf-8")
            message = self.error("fixture.macro_roundtrip", path=str(path), out=str(self.root / "never.json"))["message"]
            self.assertIn(expected, message)
            self.assertIn(fragment, desktop_source, expected)  # the desktop's own wording

    def test_applet_respond_follows_the_desktop_rules(self):
        """The shared tracker: the desktop's codes and texts (foreground_applet.cpp) for every refusal."""
        desktop_source = (SOURCE / "yuzu" / "foreground_applet.cpp").read_text(encoding="utf-8")
        self.assertEqual(self.error("applet.respond", action="ok")["code"], "no_applet")
        self.call("fixture.applet", action="show")
        status = self.call("fixture.applet", action="last")["status"]
        self.assertEqual((status["kind"], status["actions"], status["accepts_text"], status["response_pending"]),
                         ("software_keyboard", ["ok", "cancel"], True, False))
        for key in ("since_ms", "since_frame"):
            self.assertIn(key, status)
        for params in ({"action": "maybe"}, {"action": "cancel", "text": "x"}, {"action": "ok", "text": 5},
                       {"action": "ok", "extra": 1}):
            error = self.error("applet.respond", **params)
            self.assertEqual(error["code"], "invalid_params")
            self.assertIn(error["message"], desktop_source)
        self.assertEqual(self.call("applet.respond", action="ok", text="EDEN"),
                         {"kind": "software_keyboard", "action": "ok"})
        self.assertEqual(self.call("fixture.applet", action="last")["last"], {"cancel": False, "text": "EDEN"})
        self.call("fixture.applet", action="show", cancel=False)
        rejected = self.error("applet.respond", action="cancel")
        self.assertEqual(rejected["code"], "applet_response_rejected")
        self.assertIn(rejected["message"], desktop_source)
        self.call("fixture.applet", action="show", refuse=True)
        self.assertEqual(self.error("applet.respond", action="ok")["code"], "applet_response_rejected")
        self.call("fixture.applet", action="clear")
        self.assertEqual(self.error("applet.respond", action="ok")["code"], "no_applet")

    def raw(self, timeout=2):
        connection = desktop.RawConnection.__new__(desktop.RawConnection)
        connection.buffer = bytearray()
        connection.pipe = None
        connection.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        connection.sock.settimeout(timeout)
        connection.sock.connect(abstract(self.path))
        return connection


# Every other desktop test drives Qt widgets: not collected here.
for _name in dir(desktop.LiveControl):
    if _name.startswith("test_") and _name not in SHARED and _name not in PosixControl.__dict__:
        setattr(PosixControl, _name, None)


@unittest.skipIf(os.name == "nt" or not os.environ.get("EDEN_CONTROL_POSIX_FIXTURE"),
                 "set EDEN_CONTROL_POSIX_FIXTURE (Linux)")
class PosixWrongPeer(PosixControl):
    """A server that allows another uid only: this test's connections are closed before any byte is read."""

    allow_uids = (os.getuid() + 1,) if hasattr(os, "getuid") else ()

    def test_wrong_peer_is_closed_unread(self):
        with self.raw() as connection:
            try:
                connection.send(b'{"id":1,"method":"ping"}\n')
            except OSError:
                pass  # closed before the send: also a refusal
            with self.assertRaises((ConnectionError, OSError)):
                connection.readline()
        response = subprocess.run([sys.executable, str(SOURCE.parent / "tools" / "edenctl.py"), "--socket", self.path,
                                   "ping"], capture_output=True, text=True)
        self.assertNotEqual(response.returncode, 0)
        self.until(lambda: (self.root / "control.jsonl").exists() and self.log_entries()[1])
        _, entries = self.log_entries()
        # Only refusals, and they name nobody: no uid, no request.
        self.assertTrue(all(set(e) == {"event", "time", "elapsed_ms"} and e["event"] == "peer_refused"
                            for e in entries), entries)


for _name in [n for n in dir(PosixWrongPeer) if n.startswith("test_") and n != "test_wrong_peer_is_closed_unread"]:
    setattr(PosixWrongPeer, _name, None)


if __name__ == "__main__":
    unittest.main()
