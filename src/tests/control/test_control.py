# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Protocol and real Qt lifecycle tests; EDEN_CONTROL_FIXTURE selects the built fixture."""

import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
from edenctl import PIPE_PREFIX, Client, open_pipe

WINDOWS = os.name == "nt"
# Windows has no AF_UNIX for QLocalServer: Eden listens on a named pipe with the same JSON lines.
UNIX_ONLY = unittest.skipIf(WINDOWS, "Unix socket semantics (stale socket files, idle reaping of raw sockets)")


class RawConnection:
    """One raw control connection, a Unix socket or a Windows named pipe, for transport-level tests."""

    def __init__(self, path, timeout=2):
        self.buffer = bytearray()
        if str(path).startswith(PIPE_PREFIX):
            self.sock, self.pipe = None, open_pipe(str(path), time.monotonic() + timeout)
        else:
            self.pipe = None
            self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.sock.settimeout(timeout)
            self.sock.connect(str(path))

    def send(self, data):
        if self.sock:
            self.sock.sendall(data)
        else:
            self.pipe.write(data)

    def readline(self):
        while b"\n" not in self.buffer:
            chunk = self.sock.recv(65536) if self.sock else self.pipe.read(65536)
            if not chunk:
                raise ConnectionError("closed before a full line")
            self.buffer.extend(chunk)
        line, _, rest = bytes(self.buffer).partition(b"\n")
        self.buffer = bytearray(rest)
        return line

    def close(self):
        (self.sock or self.pipe).close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

FIXTURE_ENV = dict(os.environ, QT_QPA_PLATFORM="offscreen", EDEN_CONTROL_IDLE_TIMEOUT_MS="1000")
# The fixture room's code (control_fixture.cpp). Crockford Base32, the adapter's alphabet.
FIXTURE_CODE = "K7QM-4XRP"
# Anything shaped like a shown room code: "XXXX-XXXX", upper case as the window draws it.
CODE_SHAPE = re.compile(r"(?<![0-9A-Za-z])[0-9A-Z]{4}-[0-9A-Z]{4}(?![0-9A-Za-z])")
# The fixture's own code in every accepted entry form, run together too.
CODE_FORMS = tuple({form for base in (FIXTURE_CODE, FIXTURE_CODE.replace("-", ""), FIXTURE_CODE.replace("-", " "))
                    for form in (base, base.lower())})
ROOM_METHODS = ("room.create", "room.code", "room.join", "room.status", "room.leave")


def code_shaped(text):
    """True when text holds the fixture code in any form, or anything shaped like a shown code."""
    return any(form.lower() in text.lower() for form in CODE_FORMS) or CODE_SHAPE.search(text) is not None


def code_shaped_strings(value):
    """Every string in a JSON value (keys included) that is code_shaped."""
    if isinstance(value, dict):
        return [s for key, item in value.items() for s in code_shaped_strings(key) + code_shaped_strings(item)]
    if isinstance(value, list):
        return [s for item in value for s in code_shaped_strings(item)]
    return [value] if isinstance(value, str) and code_shaped(value) else []


class LiveControl(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="eden-control-test-")
        self.root = Path(self.directory.name)
        self.path = (PIPE_PREFIX + "eden-control-test-" + self.root.name) if WINDOWS else self.root / "control.sock"
        self.stderr = (self.root / "stderr").open("wb")
        env = dict(FIXTURE_ENV)
        if self._testMethodName == "test_composite_at_200_percent_matches_window_pixels":
            env["QT_SCALE_FACTOR"] = "2"
            env["QT_QPA_PLATFORM"] = "xcb"
        self.process = subprocess.Popen([os.environ["EDEN_CONTROL_FIXTURE"], "--control-socket", str(self.path),
                                         "--control-log", str(self.root / "control.jsonl")], env=env,
                                        stdout=self.stderr, stderr=subprocess.STDOUT)
        self.addCleanup(self.cleanup)
        self.client = Client(self.path, timeout=2)
        self.until(lambda: self.client.request("ping")["ok"])

    def cleanup(self):
        self.process.terminate()
        try:
            self.process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait(timeout=3)
        self.stderr.close()
        self.directory.cleanup()

    def until(self, predicate, timeout=3):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                result = predicate()
                if result:
                    return result
            except (OSError, KeyError, StopIteration):
                pass
            time.sleep(0.02)
        self.fail("condition was not reached before deadline")

    def call(self, method, **params):
        response = self.client.request(method, params)
        self.assertTrue(response["ok"], response)
        return response["result"]

    def finished(self, job):
        return self.until(lambda: (j if (j := self.call("jobs.get", job=job))["state"] in ("done", "error") else None))

    def job(self, method, **params):
        accepted = self.call(method, **params)
        self.assertTrue(accepted["accepted"])
        result = self.finished(accepted["job"])
        self.assertEqual(result["state"], "done", result)
        return result["response"]["result"]

    def failed_job(self, method, **params):
        result = self.finished(self.call(method, **params)["job"])
        self.assertEqual(result["state"], "error", result)
        return result["response"]["error"]["code"]

    def note(self):
        return self.call("fixture.note")["text"]

    def named(self, method, name, **params):
        return next(o for o in self.call(method, **params) if o["name"] == name)

    def test_keyboard_applet_status_capture_and_respond(self):
        self.assertIsNone(self.call("status")["applet"])
        self.call("fixture.applet", kind="software_keyboard")
        applet = self.call("status")["applet"]
        self.assertEqual((applet["kind"], applet["mode"], applet["since_frame"]),
                         ("software_keyboard", "normal", 37))
        self.assertGreater(applet["since_ms"], 0)
        self.assertEqual(applet["actions"], ["ok", "cancel"])
        self.assertTrue(applet["accepts_text"])
        still = self.call("ui.screenshot", path=str(self.root / "keyboard.png"))
        self.assertEqual(still["applet"], applet)
        for params, error in [({"action": "skip"}, "invalid_params"),
                              ({"action": "ok", "text": 2}, "invalid_params"),
                              ({"action": "ok", "text": "x" * 13}, "applet_response_rejected")]:
            self.assertEqual(self.client.request("applet.respond", params)["error"]["code"], error)
            self.assertEqual(self.call("status")["applet"], applet)
        cli = Path(__file__).resolve().parents[3] / "tools" / "edenctl.py"
        response = subprocess.run([sys.executable, str(cli), "--socket", str(self.path),
                                   "applet", "respond", "ok", "--text", "Arena"],
                                  check=True, capture_output=True, text=True)
        self.assertTrue(json.loads(response.stdout)["ok"])
        self.assertEqual(self.note(), "Arena")
        self.assertIsNone(self.call("status")["applet"])
        self.assertIsNone(self.call("ui.screenshot", target="main", path=str(self.root / "after.png"))["applet"])
        self.assertEqual(self.client.request("applet.respond", {"action": "ok"})["error"]["code"], "no_applet")

    def test_renderer_still_reports_pixels_applet_and_save_result(self):
        self.call("fixture.renderer", mode="ready")
        self.call("fixture.applet", kind="error")
        path = self.root / "renderer.png"
        applet = self.call("status")["applet"]
        cli = Path(__file__).resolve().parents[3] / "tools" / "edenctl.py"
        process = subprocess.run([sys.executable, str(cli), "--socket", str(self.path), "screenshot",
                                  str(path), "--target", "renderer"], check=True, capture_output=True, text=True)
        result = json.loads(process.stdout)["result"]
        self.assertEqual(result["backend"], "renderer")
        self.assertEqual((result["width"], result["height"]), (96, 64))
        self.assertEqual(result["applet"], applet)
        self.assertEqual(path.read_bytes()[:8], b"\x89PNG\r\n\x1a\n")
        self.assertEqual(self.failed_job("renderer.screenshot", path=str(self.root / "missing" / "out.png")),
                         "capture_failed")

    def test_renderer_still_rejections_and_late_frame(self):
        path = self.root / "late.png"
        self.assertEqual(self.failed_job("renderer.screenshot", path=str(path)), "not_running")
        self.call("fixture.renderer", mode="busy")
        self.assertEqual(self.failed_job("renderer.screenshot", path=str(path)), "busy")
        self.call("fixture.renderer", mode="late")
        job = self.call("renderer.screenshot", path=str(path))["job"]
        self.assertEqual(self.failed_job("renderer.screenshot", path=str(path)), "busy")
        self.assertTrue(self.call("ping")["ready"])
        finished = self.until(lambda: (state if (state := self.call("jobs.get", job=job))["state"] == "error" else None),
                              timeout=8)
        self.assertEqual(finished["response"]["error"]["code"], "capture_timeout")
        time.sleep(0.5)
        self.assertFalse(path.exists())

    def test_error_applet_fields_and_response(self):
        self.call("fixture.applet", kind="error")
        applet = self.call("status")["applet"]
        self.assertEqual(applet["error_code"], "2123-0004")
        self.assertEqual(applet["text"], "Fixture error")
        self.assertFalse(applet["accepts_text"])
        self.assertEqual(self.client.request("applet.respond", {"action": "ok", "text": "x"})["error"]["code"],
                         "applet_response_rejected")
        self.assertEqual(self.call("applet.respond", action="cancel"), {"kind": "error", "action": "cancel"})
        self.assertEqual(self.note(), "cancelled")
        self.assertIsNone(self.call("status")["applet"])

    def test_discovery_and_options(self):
        tree = self.call("ui.tree")
        self.assertTrue(any(o["name"] == "volume" for o in tree))
        self.assertTrue(any(o["name"] == "configure" for o in self.call("ui.actions")))
        self.assertEqual(self.job("ui.set", target="volume", property="value", value=42)["value"], 42)
        self.assertEqual(self.job("ui.set", target="filename", property="text", value="game.nsp")["value"], "game.nsp")
        self.assertEqual(self.job("ui.set", target="renderer", property="currentIndex", value=1)["value"], 1)

    def test_modal_reentrancy_and_destroyed_id(self):
        accepted = self.call("ui.trigger", target="configure")
        dialog = self.until(lambda: next((o for o in self.call("ui.tree") if o["name"] == "configuration"), None))
        self.assertTrue(self.call("ping")["ready"])
        self.assertEqual(self.call("jobs.get", job=accepted["job"])["state"], "running")
        blocked = self.client.request("ui.set", {"target": "volume", "property": "value", "value": 10})
        self.assertFalse(blocked["ok"])
        self.assertEqual(blocked["error"]["code"], "modal_active")
        self.job("ui.click", target="accept")
        self.until(lambda: self.call("jobs.get", job=accepted["job"])["state"] == "done")
        missing = self.client.request("ui.close", {"target": dialog["id"]})
        self.assertFalse(missing["ok"])

    def test_disabled_control(self):
        result = self.client.request("ui.click", {"target": "disabled"})
        self.assertFalse(result["ok"])
        self.assertEqual(result["error"]["code"], "disabled")

    def test_screenshot_reports_real_dimensions(self):
        path = self.root / "capture.png"
        result = self.call("ui.screenshot", target="main", path=str(path))
        self.assertGreater(result["width"], 100)
        self.assertGreater(result["height"], 100)
        self.assertEqual(path.read_bytes()[:8], b"\x89PNG\r\n\x1a\n")

    def test_item_model_edit_and_bounds(self):
        self.assertEqual(self.call("ui.items", target="games")["rows"], 1)
        self.job("ui.select", target="games", row=0, check_state=2)
        self.assertEqual(self.call("ui.items", target="games")["items"][0]["columns"][0]["check_state"], 2)
        self.job("ui.select", target="games", row=0, column=1, value="2.0")
        self.assertEqual(self.call("ui.items", target="games")["items"][0]["columns"][1]["text"], "2.0")
        result = self.client.request("ui.items", {"target": "games", "limit": -1})
        self.assertFalse(result["ok"])

    def test_fragmented_pipeline_and_invalid_json(self):
        with RawConnection(self.path) as connection:
            connection.send(b'{"id":1,"method":"pi')
            connection.send(b'ng"}\nnot json\n{"id":2,"method":"ping"}\n')
            responses = [json.loads(connection.readline()) for _ in range(3)]
            self.assertEqual(responses[0]["id"], 1)
            self.assertEqual(responses[1]["error"]["code"], "invalid_json")
            self.assertEqual(responses[2]["id"], 2)

    def test_shutdown_with_attached_client(self):
        # A socket still owned by QLocalServer used to emit disconnected after the
        # ControlServer buffer map had already been destroyed.
        with RawConnection(self.path) as attached:
            attached.send(b'{"id":1,"method":"ping"}\n')
            self.assertIn(b'"ok":true', attached.readline())
            self.job("ui.close", target="secondary")
            self.call("ui.close", target="main")
            self.assertEqual(self.process.wait(timeout=3), 0)

    def test_oversized_request_does_not_hang_gui(self):
        with RawConnection(self.path) as connection:
            connection.send(b"x" * (1024 * 1024 + 1))
            response = json.loads(connection.readline())
            self.assertEqual(response["error"]["code"], "request_too_large")
        self.assertTrue(self.call("ping")["ready"])

    def test_invalid_property_type_is_reported_in_job(self):
        self.assertEqual(self.failed_job("ui.set", target="volume", property="value", value="bad"), "invalid_value")

    # Popup menus: the item must be activated through QMenu's keyboard path so the menu closes
    # before the handler runs, exactly as a user's Return key does.
    def test_popup_action_follows_keyboard_path(self):
        context = self.call("ui.context", target="games", row=0)
        found = self.until(lambda: self.named("ui.actions", "ctx_configure"))
        self.assertTrue(found["reachable"])
        self.assertTrue(self.call("ping")["popup"])
        self.assertEqual(self.call("jobs.get", job=context["job"])["state"], "running")
        self.assertEqual(self.job("ui.trigger", target="ctx_configure")["path"], "popup_key")
        self.until(lambda: self.call("jobs.get", job=context["job"])["state"] == "done")
        self.assertEqual(self.note(), "ctx_configure fired menu_visible=0 | menu closed")
        self.assertFalse(self.call("ping")["popup"])

    def test_disabled_popup_item_is_refused_and_menu_can_be_closed(self):
        context = self.call("ui.context", target="games", row=0)
        self.until(lambda: self.named("ui.actions", "ctx_disabled"))
        self.assertEqual(self.failed_job("ui.trigger", target="ctx_disabled"), "unavailable_action")
        self.job("ui.close", target="ctx_menu")
        self.until(lambda: self.call("jobs.get", job=context["job"])["state"] == "done")
        self.assertNotIn("disabled fired", self.note())

    def test_popup_inside_application_modal_dialog_is_reachable(self):
        configure = self.call("ui.trigger", target="configure")
        self.until(lambda: self.named("ui.tree", "dialog_games", brief=True))
        context = self.call("ui.context", target="dialog_games", row=0)
        found = self.until(lambda: self.named("ui.actions", "dlg_configure"))
        self.assertTrue(found["reachable"])
        self.assertEqual(self.job("ui.trigger", target="dlg_configure")["path"], "popup_key")
        self.until(lambda: self.call("jobs.get", job=context["job"])["state"] == "done")
        self.assertEqual(self.note(), "dlg_configure fired menu_visible=0 | menu closed")
        self.job("ui.click", target="accept")
        self.until(lambda: self.call("jobs.get", job=configure["job"])["state"] == "done")

    def test_menubar_menu_opens_through_its_title(self):
        title = next(o for o in self.call("ui.actions") if o.get("menu") and o["text"] == "Test")
        self.assertEqual(self.job("ui.trigger", target=title["id"])["path"], "menubar")
        self.until(lambda: self.call("ping")["popup"])
        self.assertTrue(self.named("ui.actions", "configure")["reachable"])
        self.job("ui.close", target="test_menu")
        self.until(lambda: not self.call("ping")["popup"])

    # Hotkey-only commands (QShortcut without a QAction) are discoverable and triggerable.
    def test_shortcut_discovery_and_trigger(self):
        shortcut = self.named("ui.actions", "bare_shortcut")
        self.assertEqual(shortcut["class"], "QShortcut")
        self.assertEqual(shortcut["shortcut"], "F10")
        self.assertTrue(shortcut["enabled"] and shortcut["visible"] and shortcut["reachable"])
        self.assertEqual(self.job("ui.trigger", target="bare_shortcut")["path"], "shortcut")
        self.assertEqual(self.note(), "bare_shortcut fired")
        self.assertEqual(self.failed_job("ui.trigger", target="disabled_shortcut"), "unavailable_shortcut")
        self.job("ui.trigger", target="fullscreen")
        self.assertEqual(self.note(), "fullscreen triggered=1")
        self.job("ui.key", target="main", key="F10")
        self.assertEqual(self.note(), "bare_shortcut fired")

    def test_action_checked_requires_trigger(self):
        self.assertEqual(self.failed_job("ui.set", target="fullscreen", property="checked", value=True), "read_only")
        self.assertEqual(self.job("ui.trigger", target="fullscreen")["path"], "trigger")
        self.assertEqual(self.note(), "fullscreen triggered=1")
        self.assertTrue(self.named("ui.actions", "fullscreen")["checked"])

    # Modality: a window-modal dialog blocks its parent chain only; unrelated windows stay usable.
    def test_window_modal_blocks_only_its_parent_chain(self):
        accepted = self.call("ui.trigger", target="window_modal")
        self.until(lambda: self.named("ui.tree", "window_modal_dialog", brief=True))
        blocked = self.client.request("ui.set", {"target": "volume", "property": "value", "value": 3})
        self.assertEqual(blocked["error"]["code"], "modal_active")
        self.assertFalse(self.named("ui.tree", "volume", brief=True)["reachable"])
        self.assertTrue(self.named("ui.tree", "secondary_button", brief=True)["reachable"])
        self.job("ui.click", target="secondary_button")
        self.assertEqual(self.note(), "secondary clicked")
        self.job("ui.click", target="window_modal_accept")
        self.until(lambda: self.call("jobs.get", job=accepted["job"])["state"] == "done")
        self.assertEqual(self.job("ui.set", target="volume", property="value", value=3)["value"], 3)

    def test_application_modal_blocks_other_windows(self):
        accepted = self.call("ui.trigger", target="configure")
        self.until(lambda: self.named("ui.tree", "configuration", brief=True))
        blocked = self.client.request("ui.click", {"target": "secondary_button"})
        self.assertEqual(blocked["error"]["code"], "modal_active")
        self.job("ui.click", target="accept")
        self.until(lambda: self.call("jobs.get", job=accepted["job"])["state"] == "done")

    # Screenshots: the default target must work when no window has keyboard focus, and child
    # captures must come from the already-native window rather than making the child native.
    def test_active_target_falls_back_to_a_visible_window(self):
        self.assertFalse(self.call("fixture.deactivate")["active_window"])
        result = self.call("ui.screenshot", path=str(self.root / "active.png"))
        self.assertGreater(result["width"], 100)
        self.assertEqual(result["target"], self.named("ui.tree", "main", brief=True)["id"])
        self.assertTrue(any(o["name"] == "main" for o in self.call("ui.tree", target="active", brief=True)))

    def test_child_screenshot_is_cropped_from_its_window(self):
        whole = self.call("ui.screenshot", target="main", path=str(self.root / "main.png"))
        child = self.call("ui.screenshot", target="volume", path=str(self.root / "volume.png"))
        self.assertGreater(child["width"], 10)
        self.assertLess(child["width"], whole["width"])
        self.assertLess(child["height"], 100)

    # A screenshot must say where its pixels came from and never pass off a blank image as a capture.
    def test_screenshot_reports_backend_and_uniformity(self):
        result = self.call("ui.screenshot", target="main", path=str(self.root / "report.png"))
        self.assertIn(result["backend"], ("x11-window", "screen-window", "widget-render"))
        self.assertFalse(result["uniform"], result)
        status = self.call("ui.screenshot", target="status", path=str(self.root / "status.png"))
        self.assertFalse(status["uniform"], status)
        self.assertEqual(status["target"], self.named("ui.tree", "status", brief=True)["id"])

    def test_screenshot_all_composites_every_visible_window(self):
        accepted = self.call("ui.trigger", target="configure")
        self.until(lambda: self.named("ui.tree", "configuration", brief=True))
        result = self.call("ui.screenshot", target="all", path=str(self.root / "all.png"))
        self.assertEqual(result["backend"], "composite")
        self.assertFalse(result["uniform"])
        classes = {w["class"] for w in result["windows"]}
        self.assertTrue({"QMainWindow", "QDialog"} <= classes, classes)
        self.assertTrue(all(not w["uniform"] for w in result["windows"]), result["windows"])
        self.assertGreaterEqual(result["width"], max(w["geometry"][2] for w in result["windows"]))
        self.job("ui.click", target="accept")
        self.until(lambda: self.call("jobs.get", job=accepted["job"])["state"] == "done")

    @unittest.skipUnless(os.environ.get("EDEN_CONTROL_TEST_XCB") == "1" and os.environ.get("DISPLAY"),
                         "200% capture regression requires an X11 DISPLAY")
    def test_composite_at_200_percent_matches_window_pixels(self):
        try:
            from PIL import Image, ImageChops
        except ImportError:
            self.skipTest("PIL is required to inspect pixels")

        self.job("ui.close", target="secondary")
        whole_path = self.root / "whole-2x.png"
        all_path = self.root / "all-2x.png"
        whole = self.until(lambda: (r if (r := self.call("ui.screenshot", target="main", path=str(whole_path)))["backend"] == "x11-window" and not r["uniform"] else None), timeout=10)
        composite = self.call("ui.screenshot", target="all", path=str(all_path))
        self.assertGreater(whole["width"], 1000)
        self.assertEqual((whole["width"], whole["height"]),
                         (composite["width"], composite["height"]))

        def status_bounds(path):
            with Image.open(path) as image:
                red, green, blue = image.convert("RGB").split()
                mask = ImageChops.multiply(red.point(lambda v: 255 if v > 200 else 0),
                                          blue.point(lambda v: 255 if v > 200 else 0))
                return ImageChops.multiply(mask, green.point(lambda v: 255 if v < 60 else 0)).getbbox()

        expected = status_bounds(whole_path)
        self.assertIsNotNone(expected)
        self.assertEqual(status_bounds(all_path), expected)

    def test_tree_filters_and_schema(self):
        brief = self.call("ui.tree", brief=True)
        self.assertTrue(brief and all("properties" not in o for o in brief))
        spins = self.call("ui.tree", **{"class": "QSpinBox"})
        self.assertTrue(spins and all(o["class"] == "QSpinBox" for o in spins))
        self.assertTrue(all(o["visible"] for o in self.call("ui.tree", visible_only=True, brief=True) if "visible" in o))
        schema = self.call("schema")
        for method in ("ui.trigger", "ui.screenshot", "input.state", "jobs.get"):
            self.assertIn(method, schema["methods"])
        self.assertIn("ui.trigger", schema["params"])
        self.assertIn("modal_active", schema["errors"])
        self.assertGreaterEqual(schema["limits"]["connections"], 16)
        self.assertEqual(schema["limits"]["idle_timeout_ms"], 1000)

    # Transport bounds: idle connections are reaped and cannot starve the watchdog's ping.
    @UNIX_ONLY
    def test_idle_connections_are_reaped_and_do_not_starve_pings(self):
        idle = []
        for _ in range(40):
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.settimeout(2)
            sock.connect(str(self.path))
            idle.append(sock)
        try:
            self.until(lambda: self.client.request("ping")["ok"], timeout=4)

            def all_closed():
                for sock in idle:
                    sock.settimeout(0.05)
                    try:
                        if sock.recv(1) != b"":
                            return False
                    except socket.timeout:
                        return False
                    except OSError:
                        pass
                return True
            self.until(all_closed, timeout=4)
        finally:
            for sock in idle:
                sock.close()
        self.assertTrue(self.call("ping")["ready"])

    # Socket ownership: a live endpoint is never replaced; a dead socket file is reclaimed.
    @UNIX_ONLY
    def test_second_server_refuses_live_socket_and_reclaims_stale(self):
        second = subprocess.run([os.environ["EDEN_CONTROL_FIXTURE"], "--control-socket", str(self.path)],
                                env=FIXTURE_ENV, capture_output=True, text=True, timeout=15)
        self.assertEqual(second.returncode, 2, second.stderr)
        self.assertIn("socket_in_use", second.stderr)
        self.assertEqual(self.call("ping")["pid"], self.process.pid)
        self.process.kill()
        self.process.wait(timeout=5)
        self.assertTrue(self.path.exists())
        third = subprocess.Popen([os.environ["EDEN_CONTROL_FIXTURE"], "--control-socket", str(self.path)],
                                 env=FIXTURE_ENV, stdout=self.stderr, stderr=subprocess.STDOUT)
        try:
            self.assertEqual(self.until(lambda: self.client.request("ping"))["result"]["pid"], third.pid)
        finally:
            third.kill()
            third.wait(timeout=5)

    # Room by code (Ruling 1328). The fixture's room stands in for Eden's room-by-code window; the server's policy,
    # job model and secrecy are the real ones.
    def error(self, method, **params):
        response = self.client.request(method, params)
        self.assertFalse(response["ok"], response)
        return response["error"]

    def room_status(self):
        return self.call("room.status")

    def test_room_schema_and_status_shape(self):
        schema = self.call("schema")
        for method in ROOM_METHODS:
            self.assertIn(method, schema["methods"])
            self.assertIn(method, schema["params"])
        for code in ("invalid_code", "in_room", "no_code", "no_interface", "nickname_required", "lan_online",
                     "closing", "already_hosting", "handed_over", "busy", "not_ready"):
            self.assertIn(code, schema["errors"])
        status = self.room_status()
        self.assertEqual(set(status), {"role", "members", "capacity", "attaching", "admission", "code_shown",
                                       "seconds_left", "progress", "failure", "hold"})
        self.assertEqual(status["role"], "none")
        self.assertNotIn("code", status)
        for method in ("room.create", "room.code", "room.status", "room.leave"):
            self.assertEqual(self.error(method, extra=1)["code"], "invalid_params")

    def test_room_methods_wait_for_the_frontend(self):
        self.call("fixture.room", action="detach")
        for method in ROOM_METHODS:
            params = {"code": FIXTURE_CODE} if method == "room.join" else {}
            self.assertEqual(self.error(method, **params)["code"], "not_ready")

    def test_room_create_code_status_new_code_and_leave(self):
        self.assertEqual(self.error("room.code")["code"], "no_code")
        accepted = self.call("room.create")
        self.assertTrue(accepted["accepted"])  # returns at once; the press runs as a job on the Qt thread
        self.assertEqual(self.finished(accepted["job"])["response"]["result"]["role"], "creator")
        status = self.room_status()
        self.assertEqual((status["role"], status["members"], status["capacity"], status["attaching"],
                          status["admission"], status["code_shown"], status["seconds_left"]),
                         ("creator", 1, 8, 0, "open", True, 299))
        self.assertEqual(self.call("room.code"), {"code": FIXTURE_CODE, "seconds_left": 299})
        self.assertEqual(self.error("room.create")["code"], "already_hosting")
        # 10 s later the button is New Code and room.create presses it, although the code is valid.
        self.call("fixture.room", action="age")
        self.assertEqual(self.room_status()["seconds_left"], 290)
        self.assertEqual(self.job("room.create")["seconds_left"], 299)
        self.assertEqual(self.error("room.create")["code"], "already_hosting")
        # The code expired: no code to hand out; room.create presses New Code.
        self.call("fixture.room", action="expire")
        status = self.room_status()
        self.assertEqual((status["admission"], status["code_shown"], status["seconds_left"]), ("ended", False, None))
        self.assertEqual(self.error("room.code")["code"], "no_code")
        self.assertEqual(self.job("room.create")["admission"], "open")
        self.assertEqual(self.call("room.code")["code"], FIXTURE_CODE)
        # A handed-over room admits nobody new: no code, no New Code.
        self.call("fixture.room", action="hand_over")
        self.assertEqual(self.error("room.code")["code"], "no_code")
        self.assertEqual(self.error("room.create")["code"], "handed_over")
        self.assertEqual(self.job("room.leave")["role"], "none")
        self.assertEqual(self.error("room.code")["code"], "no_code")
        self.assertEqual(self.job("room.leave")["role"], "none")  # idempotent

    def test_room_code_only_for_the_creator(self):
        self.assertEqual(self.job("room.join", code=FIXTURE_CODE)["role"], "joining")
        self.assertEqual(self.error("room.code")["code"], "no_code")
        self.assertEqual(self.error("room.create")["code"], "busy")
        self.assertEqual(self.error("room.join", code=FIXTURE_CODE)["code"], "busy")
        self.call("fixture.room", action="admit")
        status = self.room_status()
        self.assertEqual((status["role"], status["members"], status["code_shown"]), ("guest", 2, False))
        self.assertEqual(self.error("room.code")["code"], "no_code")
        self.assertEqual(self.error("room.create")["code"], "in_room")
        self.assertEqual(self.error("room.join", code=FIXTURE_CODE)["code"], "in_room")
        self.assertEqual(self.job("room.leave")["role"], "none")

    def test_room_join_refuses_invalid_codes_at_once(self):
        before = len(self.call("jobs.list"))
        for code in ("", "   ", "ABCD", "K7QM-4XRU", "K7QM-4XRP-1", "K7QM4XRPP", "K7QM-4XR?"):
            error = self.error("room.join", code=code)
            self.assertEqual(error["code"], "invalid_code", code)
            self.assertEqual(code_shaped_strings(error), [])
            if code.strip():
                self.assertNotIn(code.strip(), error["message"])
        for params in ({}, {"code": 12345678}, {"code": None}, {"code": FIXTURE_CODE, "nickname": "Player"},
                       {"code": FIXTURE_CODE, "target": FIXTURE_CODE}):
            self.assertEqual(self.error("room.join", **params)["code"], "invalid_params")
        self.assertEqual(len(self.call("jobs.list")), before)  # refused before any job
        self.assertEqual(self.room_status()["role"], "none")

    def test_room_join_takes_the_entry_forms_the_field_takes(self):
        self.assertEqual(self.job("room.join", code="k7qm 4xrp")["role"], "joining")
        self.assertEqual(self.call("fixture.room", action="peek")["input"], FIXTURE_CODE)

    def test_room_refusals_from_the_button_path(self):
        for hold, code in (("nickname", "nickname_required"), ("lan_online", "lan_online"),
                           ("interface", "no_interface"), ("closing", "closing")):
            self.call("fixture.room", action="hold", reason=hold)
            self.assertEqual(self.failed_job("room.create"), code)
            self.assertEqual(self.failed_job("room.join", code=FIXTURE_CODE), code)
            self.assertEqual(self.room_status()["hold"], hold)
        self.call("fixture.room", action="hold", reason="")
        self.assertEqual(self.job("room.create")["role"], "creator")

    def test_room_code_never_in_log_tree_jobs_or_errors(self):
        self.job("room.create")
        self.assertEqual(self.call("room.code")["code"], FIXTURE_CODE)
        peek = self.call("fixture.room", action="peek")
        self.assertIn(FIXTURE_CODE, peek["label"])   # the window does show the code ...
        self.assertIn(FIXTURE_CODE, peek["status"])
        tree = self.call("ui.tree")                  # ... and ui.tree, with every property, does not
        self.assertEqual(code_shaped_strings(tree), [])
        label = self.named("ui.tree", "room_code_label")
        self.assertTrue(label["redacted"])
        self.assertNotIn("text", label.get("properties", {}))
        self.job("room.leave")
        self.job("room.join", code=FIXTURE_CODE)
        self.assertEqual(self.call("fixture.room", action="peek")["input"], FIXTURE_CODE)
        self.assertEqual(code_shaped_strings(self.call("ui.tree")), [])
        set_result = self.job("ui.set", target="room_code_input", property="text", value=FIXTURE_CODE)
        self.assertNotIn("value", set_result)
        self.error("room.join", code="K7QM-4XRU")
        self.error("room.join", code=FIXTURE_CODE, target=FIXTURE_CODE)
        self.assertEqual(code_shaped_strings(self.call("jobs.list")), [])
        self.assertEqual(code_shaped_strings(self.room_status()), [])
        self.job("room.leave")
        log = (self.root / "control.jsonl").read_text(encoding="utf-8")
        self.assertFalse(code_shaped(log))
        entries = [json.loads(line) for line in log.splitlines()]
        rooms = [e for e in entries if str(e.get("method", "")).startswith("room.")]
        self.assertGreaterEqual(len(rooms), 6)
        self.assertTrue(all(set(e) == {"event", "id", "method", "time", "elapsed_ms"} for e in rooms), rooms)
        for entry in entries:
            self.assertEqual(code_shaped_strings(entry), [], entry)

    def test_edenctl_room_join_reads_the_code_from_stdin(self):
        cli = [sys.executable, str(Path(__file__).resolve().parents[3] / "tools" / "edenctl.py"), "--socket", str(self.path)]
        refused = subprocess.run(cli + ["room", "join", FIXTURE_CODE], capture_output=True, text=True)
        self.assertEqual(refused.returncode, 2)  # no code on the command line
        self.assertFalse(code_shaped(refused.stdout + refused.stderr))
        empty = subprocess.run(cli + ["room", "join"], input="", capture_output=True, text=True)
        self.assertEqual(json.loads(empty.stdout)["error"]["code"], "client_error")
        joined = subprocess.run(cli + ["--wait", "3", "room", "join"], input=FIXTURE_CODE + "\n",
                                capture_output=True, text=True, check=True)
        self.assertEqual(json.loads(joined.stdout)["result"]["role"], "joining")
        self.assertFalse(code_shaped(joined.stdout + joined.stderr))
        self.assertEqual(json.loads(subprocess.run(cli + ["--wait", "3", "room", "leave"], capture_output=True,
                                                   text=True, check=True).stdout)["result"]["role"], "none")
        subprocess.run(cli + ["--wait", "3", "room", "create"], capture_output=True, text=True, check=True)
        code = json.loads(subprocess.run(cli + ["room", "code"], capture_output=True, text=True, check=True).stdout)
        self.assertEqual(code["result"]["code"], FIXTURE_CODE)
        status = json.loads(subprocess.run(cli + ["room", "status"], capture_output=True, text=True, check=True).stdout)
        self.assertEqual(status["result"]["role"], "creator")


@unittest.skipUnless(os.environ.get("EDEN_CONTROL_TEST_XCB") == "1" and os.environ.get("DISPLAY"),
                     "set EDEN_CONTROL_TEST_XCB=1 with an X11 DISPLAY to test real window capture")
class XcbCapture(LiveControl):
    """Real X server (also Xwayland): pixels must come from the window itself, not the root window.

    Qt's QScreen::grabWindow copies from the root window whenever the target shares the root's
    depth; under Xwayland that root is empty and every grab is black. The fixture window appears on
    the desktop for the duration of the test.
    """

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="eden-control-xcb-")
        self.root = Path(self.directory.name)
        self.path = self.root / "control.sock"
        self.stderr = (self.root / "stderr").open("wb")
        env = dict(FIXTURE_ENV, QT_QPA_PLATFORM="xcb")
        self.process = subprocess.Popen([os.environ["EDEN_CONTROL_FIXTURE"], "--control-socket", str(self.path)],
                                        env=env, stdout=self.stderr, stderr=subprocess.STDOUT)
        self.addCleanup(self.cleanup)
        self.client = Client(self.path, timeout=2)
        self.until(lambda: self.client.request("ping")["ok"], timeout=10)

    def test_window_pixels_are_real(self):
        try:
            from PIL import Image
        except ImportError:
            self.skipTest("PIL is required to inspect pixels")
        path = self.root / "status.png"
        # Wait until the window is mapped and painted; the first frames after map can be empty.
        result = self.until(lambda: (r if (r := self.call("ui.screenshot", target="status", path=str(path)))["backend"] == "x11-window" and not r["uniform"] else None), timeout=10)
        self.assertEqual(result["backend"], "x11-window", result)
        self.assertNotIn("warning", result)
        with Image.open(path) as image:
            pixel = image.convert("RGB").getpixel((image.width // 2, image.height // 2))
        self.assertGreater(pixel[0], 200, pixel)
        self.assertLess(pixel[1], 60, pixel)
        self.assertGreater(pixel[2], 200, pixel)
        whole = self.call("ui.screenshot", target="main", path=str(self.root / "main.png"))
        self.assertEqual(whole["backend"], "x11-window")
        self.assertFalse(whole["uniform"])
        self.assertGreater(whole["width"], 500)

    # Inherited offscreen tests are not meaningful on a shared desktop; run only the xcb check.
    def run(self, result=None):
        if self._testMethodName != "test_window_pixels_are_real":
            return result
        return super().run(result)


class KeyboardTextCheckDispatchContract(unittest.TestCase):
    def test_silent_guest_reply_reaches_the_qt_keyboard(self):
        root = Path(__file__).resolve().parents[3]
        core = (root / "src/core/hle/service/am/frontend/applet_software_keyboard.cpp").read_text(encoding="utf-8")
        dispatch = core.split("void SoftwareKeyboard::ProcessTextCheck()", 1)[1].split("void SoftwareKeyboard::", 1)[0]
        silent = dispatch.split("case SwkbdTextCheckResult::Silent:", 1)[1].split("break;", 1)[0]
        self.assertIn("ShowTextCheckDialog(SwkbdTextCheckResult::Silent", silent)
        qt = (root / "src/yuzu/applets/qt_software_keyboard.cpp").read_text(encoding="utf-8")
        frontend = qt.split("void QtSoftwareKeyboard::ShowTextCheckDialog", 1)[1].split("\n}", 1)[0]
        self.assertIn("emit MainWindowShowTextCheckDialog(text_check_result", frontend)
        main = (root / "src/yuzu/main_window.cpp").read_text(encoding="utf-8")
        self.assertIn("software_keyboard->ShowTextCheckDialog(text_check_result, text_check_message)", main)


class GameStopDispatchContract(unittest.TestCase):
    """Keep the control stop route separate from the interactive GUI confirmation."""

    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parents[3]
        cls.adapter = (root / "src/yuzu/control_adapter.cpp").read_text(encoding="utf-8")
        cls.main_window = (root / "src/yuzu/main_window.cpp").read_text(encoding="utf-8")

    def test_control_stop_uses_noninteractive_stop_entry_point(self):
        start = self.adapter.index('if (method == QStringLiteral("game.pause")')
        end = self.adapter.index('return CS::Error(QStringLiteral("unknown_method")', start)
        stop_route = self.adapter[start:end]
        self.assertIn("window.StopGame(false);", stop_route)
        self.assertNotIn("window.OnStopGame();", stop_route)

    def test_only_control_stop_bypasses_confirmation(self):
        self.assertIsNotNone(
            re.search(
                r"void MainWindow::StopGame\(bool confirm\)\s*\{\s*"
                r"if \(!confirm \|\| ConfirmShutdownGame\(\)\)",
                self.main_window,
            ),
            "stop helper must gate the prompt on its explicit confirmation flag",
        )
        self.assertIsNotNone(
            re.search(r"void MainWindow::OnStopGame\(\)\s*\{\s*StopGame\(true\);\s*\}", self.main_window),
            "the interactive GUI stop must retain its confirmation",
        )


def function_body(source, signature):
    """The text of a C++ function definition from its signature to the closing brace at column 0."""
    start = source.index(signature)
    return source[start:source.index("\n}\n", start)]


class RoomControlDispatchContract(unittest.TestCase):
    """room.* in Eden press the room-by-code window's own buttons (Ruling 1328); UI layer only."""

    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parents[3]
        cls.window = (root / "src/yuzu/multiplayer/p2p_room.cpp").read_text(encoding="utf-8")
        cls.state = (root / "src/yuzu/multiplayer/state.cpp").read_text(encoding="utf-8")
        adapter = (root / "src/yuzu/control_adapter.cpp").read_text(encoding="utf-8")
        start = adapter.index("class RoomAdapter")
        cls.room_adapter = adapter[start:adapter.index("\n};\n", start)]
        cls.controls = {name: function_body(cls.window, f"P2PRoomWindow::{name}(")
                        for name in ("ControlCreate", "ControlJoin", "ControlCancel", "ControlSnapshot")}

    def test_create_and_join_press_the_window_buttons(self):
        self.assertIn("StartHost();", self.controls["ControlCreate"])
        self.assertIn("code_input->setText(", self.controls["ControlJoin"])
        self.assertIn("StartJoin();", self.controls["ControlJoin"])
        self.assertIn("CancelSession();", self.controls["ControlCancel"])
        room = self.room_adapter
        self.assertIn("->OnP2PRoom();", room)  # the menu item's own slot opens the window
        self.assertIn("->ControlCreate()", room)
        self.assertIn("->ControlJoin(code)", room)

    def test_leave_is_the_leave_room_action_without_its_prompt(self):
        self.assertRegex(self.state, r"bool MultiplayerState::OnCloseRoom\(\)\s*\{\s*return CloseRoom\(true\);\s*\}")
        self.assertRegex(self.state, r"bool MultiplayerState::CloseRoom\(bool confirm\)\s*\{\s*"
                                     r"if \(confirm && !NetworkMessage::WarnCloseRoom\(\)\)")
        room = self.room_adapter
        self.assertIn("CloseRoom(false)", room)
        self.assertNotIn("OnCloseRoom", room)

    def test_no_game_gate_where_the_buttons_have_none(self):
        for name in ("StartHost", "StartJoin", "PrepareMember"):
            self.assertNotIn("IsPoweredOn", function_body(self.window, f"P2PRoomWindow::{name}("))
        for body in self.controls.values():
            self.assertNotIn("IsPoweredOn", body)
        self.assertNotIn("IsPoweredOn", self.room_adapter)

    def test_no_modal_from_a_control_press(self):
        # The two modals of the button path (no interface; leave the current room?) are refused first.
        create = self.controls["ControlCreate"]
        join = self.controls["ControlJoin"]
        for body in (create, join):
            self.assertIn("GetSelectedNetworkInterface", body)
            self.assertIn("ControlInRoom()", body)
            start = body.rindex("Start")
            self.assertLess(body.index("GetSelectedNetworkInterface"), start)
            self.assertLess(body.index("ControlInRoom()"), start)
        in_room = function_body(self.window, "P2PRoomWindow::ControlInRoom(")
        self.assertIn("IsConnected()", in_room)
        self.assertIn("State::Joining", in_room)

    def test_code_widgets_are_redacted_and_never_logged(self):
        for widget in ("code_label", "status", "code_input"):
            self.assertIn(f'{widget}->setProperty("edenControlSecret", true);', self.window)
        for body in self.controls.values():
            self.assertNotIn("LOG_", body)


class FreshProfileDefaults(unittest.TestCase):
    """R15: volunteering reads OFF on a fresh profile, desktop and Android (the stored default, not a later toggle)."""

    def test_volunteering_defaults_off(self):
        root = Path(__file__).resolve().parents[3]
        qt = (root / "src/qt_common/config/uisettings.h").read_text(encoding="utf-8")
        self.assertIn('Setting<bool> multiplayer_p2p_volunteer{linkage, false, "p2p_volunteer"', qt)
        android = (root / "src/android/app/src/main/java/org/yuzu/yuzu_emu/network/NetPlayManager.kt").read_text(
            encoding="utf-8")
        self.assertIn("getBoolean(PREF_P2P_VOLUNTEER, false)", android)

if __name__ == "__main__":
    unittest.main()
