#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Attach to an opt-in Eden control socket using only the Python standard library."""

import argparse
import json
import math
import os
import socket
import sys
import time
import uuid


MAX_RESPONSE = 16 * 1024 * 1024
PIPE_PREFIX = "\\\\.\\pipe\\"


class ControlError(Exception):
    pass


def endpoint(path):
    """Where Eden's QLocalServer listens for --control-socket PATH: a Unix socket file, or on Windows the named pipe
    \\\\.\\pipe\\PATH (Qt prefixes any name that is not already a pipe path). The pipe keeps Qt's owner-only rights."""
    path = os.fspath(path)
    if os.name == "nt" and not path.startswith(PIPE_PREFIX):
        return PIPE_PREFIX + path
    return path


def open_pipe(path, deadline):
    """Opens a Windows named pipe; the server may be between connections, so the open is retried until the deadline."""
    while True:
        try:
            return open(path, "r+b", buffering=0)
        except OSError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.05)


class Client:
    def __init__(self, path, timeout=5.0):
        if not math.isfinite(timeout) or timeout <= 0:
            raise ValueError("timeout must be finite and positive")
        self.path = endpoint(path)
        self.timeout = timeout

    def request(self, method, params=None):
        request_id = uuid.uuid4().hex
        request = {"id": request_id, "method": method, "params": params or {}}
        payload = json.dumps(request, allow_nan=False, separators=(",", ":")).encode() + b"\n"
        if len(payload) > 1024 * 1024:
            raise ControlError("request exceeds 1 MiB")
        deadline = time.monotonic() + self.timeout
        if self.path.startswith(PIPE_PREFIX):
            data = self._pipe_exchange(payload, deadline)
        else:
            data = self._socket_exchange(payload, deadline)
        response = json.loads(data.split(b"\n", 1)[0])
        if not isinstance(response, dict) or response.get("id") != request_id:
            raise ControlError("invalid response or mismatched request ID")
        return response

    def _pipe_exchange(self, payload, deadline):
        # Same JSON-lines exchange over the pipe; a read blocks until Eden answers (deadline checked per chunk).
        with open_pipe(self.path, deadline) as pipe:
            pipe.write(payload)
            data = bytearray()
            while b"\n" not in data:
                if time.monotonic() >= deadline:
                    raise TimeoutError("control request deadline exceeded")
                chunk = pipe.read(65536)
                if not chunk:
                    raise ControlError("Eden disconnected before replying")
                data.extend(chunk)
                if len(data) > MAX_RESPONSE:
                    raise ControlError("response exceeds 16 MiB")
        return data

    def _socket_exchange(self, payload, deadline):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(self.timeout)
            sock.connect(self.path)
            sock.sendall(payload)
            data = bytearray()
            while b"\n" not in data:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("control request deadline exceeded")
                sock.settimeout(remaining)
                chunk = sock.recv(min(65536, MAX_RESPONSE + 1 - len(data)))
                if not chunk:
                    raise ControlError("Eden disconnected before replying")
                data.extend(chunk)
                if len(data) > MAX_RESPONSE:
                    raise ControlError("response exceeds 16 MiB")
        return data


def print_json(value):
    print(json.dumps(value, ensure_ascii=False, allow_nan=False, separators=(",", ":")), flush=True)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", default=os.environ.get("EDEN_CONTROL_SOCKET"),
                        help="the path passed to Eden --control-socket; on Windows the named pipe \\\\.\\pipe\\NAME")
    parser.add_argument("--timeout", type=float, default=5.0,
                        help="total deadline for each request in seconds (default: 5)")
    parser.add_argument("--wait", type=float, default=0,
                        help="wait up to N seconds for a returned job; modal dialogs may need another client")
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("ping", "status", "schema", "actions", "tree", "settings"):
        commands.add_parser(name)
    call = commands.add_parser("call", help="invoke any discovered protocol method")
    call.add_argument("method")
    call.add_argument("params", nargs="?", default="{}", help="JSON object, or - to read stdin")
    commands.add_parser("attach", help="read JSON requests from stdin; one JSON response per line")
    ldn = commands.add_parser("ldn", help="configure and control Local Wireless networking")
    ldn_commands = ldn.add_subparsers(dest="ldn_command", required=True)
    ldn_configure = ldn_commands.add_parser("configure", help="select backend before boot; use settings.save to persist")
    ldn_configure.add_argument("backend", choices=("room", "ldn_mitm"))
    ldn_configure.add_argument("--interface", help="real interface name; omit to retain selection")
    for name in ("start", "stop", "status"):
        ldn_commands.add_parser(name)
    trace = commands.add_parser("trace", help="persistent guest tracing (use schema for field details)")
    persistent_commands = trace.add_subparsers(dest="persistent_command", required=True)
    for name in ("configure", "arm", "disarm", "list", "counters", "read", "clear", "unmapped_access"):
        command = persistent_commands.add_parser(name)
        command.add_argument("params", nargs="?", default="{}", help="JSON object, or - for stdin")
    modules = commands.add_parser("modules", help="list loaded guest modules")
    modules.add_argument("module_command", choices=["list"])
    symbols = commands.add_parser("symbols", help="load a matching unstripped ELF")
    symbols.add_argument("symbol_command", choices=["load"])
    symbols.add_argument("module")
    symbols.add_argument("elf")
    tracepoint = commands.add_parser("tracepoint", help="capture one bounded guest instruction hit and automatically continue")
    trace_commands = tracepoint.add_subparsers(dest="trace_command", required=True)
    trace_arm = trace_commands.add_parser("arm")
    trace_arm.add_argument("address", help="guest instruction address, decimal or 0x hexadecimal")
    trace_arm.add_argument("--register", dest="registers", action="append", required=True,
                           choices=[f"x{i}" for i in range(31)] + ["sp", "pc", "pstate"])
    trace_memory = trace_arm.add_mutually_exclusive_group()
    trace_memory.add_argument("--memory-address", help="fixed guest buffer address")
    trace_memory.add_argument("--memory-register", choices=[f"x{i}" for i in range(31)] + ["sp", "pc"])
    trace_arm.add_argument("--memory-offset", type=int)
    trace_arm.add_argument("--memory-size", type=int, help="1..4096 bytes; defaults to 64 when a buffer is selected")
    trace_arm.add_argument("--timeout-ms", type=int, default=5000,
                           help="1..600000 ms (up to 10 minutes; default 5000); one hit maximum")
    trace_commands.add_parser("status")
    trace_commands.add_parser("cancel")
    recording = commands.add_parser("recording", help="record game frames to GIF or MP4")
    record_commands = recording.add_subparsers(dest="record_command", required=True)
    record_start = record_commands.add_parser("start")
    record_start.add_argument("path", help="absolute .gif or .mp4 path on the Eden host (must not exist)")
    record_start.add_argument("--format", choices=("gif", "mp4"))
    record_start.add_argument("--fps", type=int)
    record_start.add_argument("--width", type=int)
    record_start.add_argument("--duration-ms", type=int)
    record_start.add_argument("--bitrate-kbps", type=int)
    record_commands.add_parser("stop")
    record_commands.add_parser("status")
    macro = commands.add_parser("macro", help="record, branch, and play named input macros")
    macro_commands = macro.add_subparsers(dest="macro_command", required=True)
    for name in ("list", "status", "stop"):
        macro_commands.add_parser(name)
    for name in ("play", "inspect", "record-from", "bind"):
        sub = macro_commands.add_parser(name)
        source = sub.add_mutually_exclusive_group(required=True)
        source.add_argument("--name", help="saved macro name")
        source.add_argument("--path", help="absolute macro file path on the Eden host")
        if name in ("play", "record-from"):
            sub.add_argument("--player", type=int, choices=range(10))
        if name == "record-from":
            sub.add_argument("--marker", required=True)
            sub.add_argument("--new-name", required=True)
            sub.add_argument("--output-path")
            sub.add_argument("--countdown-ms", type=int, default=3000)
        if name == "bind":
            sub.add_argument("--keyboard", default="", help="e.g. Ctrl+Alt+1; empty clears")
            sub.add_argument("--gamepad", default="", help="e.g. l+r+plus; empty clears")
    take = macro_commands.add_parser("record")
    take.add_argument("name")
    take.add_argument("--path")
    take.add_argument("--player", type=int, choices=range(10), default=0)
    take.add_argument("--countdown-ms", type=int, default=3000)
    marker = macro_commands.add_parser("marker")
    marker.add_argument("--name")
    shortcuts = macro_commands.add_parser("shortcuts")
    shortcuts.add_argument("--marker-keyboard")
    shortcuts.add_argument("--marker-gamepad")
    room = commands.add_parser("room", help="room by code: create, code, join (code from stdin), status, leave")
    room_commands = room.add_subparsers(dest="room_command", required=True)
    for name, text in (("create", "press Create Room (New Code once the code expired); returns a job"),
                       ("code", "print the code to hand out (the room's creator only, while it is valid)"),
                       ("join", "join with the code read from the first line of stdin, never from the command line"),
                       ("status", "role, members, capacity, admission; never the code"),
                       ("leave", "cancel an attempt or leave the room; returns a job")):
        room_commands.add_parser(name, help=text)
    applet = commands.add_parser("applet", help="respond to the foreground frontend applet")
    respond = applet.add_subparsers(dest="applet_command", required=True).add_parser("respond")
    respond.add_argument("action", choices=["ok", "cancel"])
    respond.add_argument("--text", help="keyboard replacement text for ok; omitted keeps current input")
    screenshot = commands.add_parser("screenshot", help="capture a GUI window or screen")
    screenshot.add_argument("path")
    screenshot.add_argument("--target", default="active", help="renderer for guest pixels, or a UI target (default active)")
    trigger = commands.add_parser("trigger", help="trigger a discovered QAction")
    trigger.add_argument("target")
    click = commands.add_parser("click", help="click a discovered widget")
    click.add_argument("target")
    set_value = commands.add_parser("set", help="set a discovered widget property")
    set_value.add_argument("target")
    set_value.add_argument("property")
    set_value.add_argument("value", help="JSON value, e.g. true, 42, or '\"text\"'")
    button = commands.add_parser("button")
    button.add_argument("button")
    button.add_argument("--player", type=int, default=0)
    button.add_argument("--state", choices=("press", "release", "tap"), default="tap")
    button.add_argument("--duration-ms", type=int, default=100)
    stick = commands.add_parser("stick")
    stick.add_argument("stick", choices=("left", "right"))
    stick.add_argument("x", type=float)
    stick.add_argument("y", type=float)
    stick.add_argument("--player", type=int, default=0)
    commands.add_parser("release", help="release every injected controller/touch input")
    motion = commands.add_parser("motion", help="send gyro radians/s and acceleration in G")
    motion.add_argument("--player", type=int, default=0)
    motion.add_argument("--sensor", choices=("both", "left", "right"), default="both")
    motion.add_argument("--gyro", type=float, nargs=3, required=True, metavar=("X", "Y", "Z"))
    motion.add_argument("--accel", type=float, nargs=3, required=True, metavar=("X", "Y", "Z"))
    motion.add_argument("--delta-us", type=int, default=10000)
    touch = commands.add_parser("touch", help="send normalized touchscreen coordinates")
    touch.add_argument("state", choices=("press", "move", "release"))
    touch.add_argument("--finger", type=int, default=0)
    touch.add_argument("--x", type=float)
    touch.add_argument("--y", type=float)
    analog_trigger = commands.add_parser("analog-trigger", help="send a GameCube analog trigger")
    analog_trigger.add_argument("trigger", choices=("left", "right"))
    analog_trigger.add_argument("value", type=float)
    analog_trigger.add_argument("--player", type=int, default=0)
    ring = commands.add_parser("ring", help="send Ring-Con flex in [-1,1]")
    ring.add_argument("value", type=float)
    ring.add_argument("--player", type=int, default=0)
    for input_parser in (button, stick, motion, touch, analog_trigger, ring):
        input_parser.add_argument("--lease-ms", type=int, default=1000)
    argv = sys.argv[1:] if argv is None else list(argv)
    for index in range(len(argv) - 1):
        if argv[index:index + 2] == ["room", "join"] and len(argv) > index + 2:
            # Refused before argparse, which would echo the stray argument (possibly the code) to stderr.
            print_json({"ok": False, "error": {"code": "client_error",
                                               "message": "room join takes no arguments; pass the room code on stdin"}})
            return 2
    args = parser.parse_args(argv)
    if not args.socket:
        parser.error("--socket or EDEN_CONTROL_SOCKET is required")
    try:
        if not math.isfinite(args.wait) or args.wait < 0:
            raise ValueError("--wait must be finite and nonnegative")
        client = Client(args.socket, args.timeout)
        if args.command == "attach":
            failed = False
            for line in sys.stdin:
                if not line.strip():
                    continue
                try:
                    request = json.loads(line)
                    if not isinstance(request, dict) or not isinstance(request.get("method"), str):
                        raise ValueError("expected an object with a method string")
                    params = request.get("params", {})
                    if not isinstance(params, dict):
                        raise ValueError("params must be an object")
                    response = client.request(request["method"], params)
                    if "id" in request:
                        response["id"] = request["id"]
                except (OSError, ValueError, ControlError) as error:
                    response = {"ok": False, "error": {"code": "client_error", "message": str(error)}}
                print_json(response)
                failed |= not response.get("ok", False)
            return int(failed)
        method = {"actions": "ui.actions", "tree": "ui.tree", "settings": "settings.list",
                  "release": "input.reset"}.get(args.command, args.command)
        params = {}
        if args.command in ("call", "trace"):
            method = args.method if args.command == "call" else "trace." + args.persistent_command
            params = json.loads(sys.stdin.read() if args.params == "-" else args.params)
            if not isinstance(params, dict):
                raise ValueError("params must be a JSON object")
        elif args.command == "ldn":
            method = "ldn." + args.ldn_command
            if args.ldn_command == "configure":
                params = {"backend": args.backend}
                if args.interface is not None:
                    params["interface"] = args.interface
        elif args.command == "modules":
            method = "modules.list"
        elif args.command == "symbols":
            method = "symbols.load"
            params = {"module": args.module, "elf": os.path.abspath(args.elf)}
        elif args.command == "tracepoint":
            method = "tracepoint." + args.trace_command
            if args.trace_command == "arm":
                for key in ("address", "registers", "memory_address", "memory_register",
                            "memory_offset", "memory_size", "timeout_ms"):
                    value = getattr(args, key, None)
                    if value is not None:
                        params[key] = value
        elif args.command == "recording":
            method = "recording." + args.record_command
            if args.record_command == "start":
                params = {"path": args.path}
                for key in ("format", "fps", "width", "duration_ms", "bitrate_kbps"):
                    value = getattr(args, key)
                    if value is not None:
                        params[key] = value
        elif args.command == "macro":
            method = "macro." + args.macro_command.replace("-", "_")
            for key in ("name", "path", "player", "countdown_ms", "marker", "new_name",
                        "output_path", "keyboard", "gamepad", "marker_keyboard", "marker_gamepad"):
                value = getattr(args, key, None)
                if value is not None:
                    params[key] = value
        elif args.command == "room":
            method = "room." + args.room_command
            if args.room_command == "join":
                # The code arrives on stdin (e.g. over ssh) so it never sits in an argument list or a shell history.
                code = sys.stdin.readline().strip()
                if not code:
                    raise ValueError("room join reads the room code from the first line of stdin; none was given")
                params = {"code": code}
        elif args.command == "applet":
            method, params = "applet.respond", {"action": args.action}
            if args.text is not None:
                params["text"] = args.text
        elif args.command == "screenshot":
            params = {"path": os.path.abspath(args.path)}
            if args.target == "renderer":
                method = "renderer.screenshot"
                if not args.wait:
                    args.wait = 10
            else:
                method = "ui.screenshot"
                params["target"] = args.target
        elif args.command in ("trigger", "click"):
            method, params = "ui." + args.command, {"target": args.target}
        elif args.command == "set":
            method, params = "ui.set", {"target": args.target, "property": args.property,
                                       "value": json.loads(args.value)}
        elif args.command == "button":
            method, params = "input.button", {"button": args.button, "player": args.player,
                                              "state": args.state, "duration_ms": args.duration_ms}
        elif args.command == "stick":
            method, params = "input.stick", {"stick": args.stick, "player": args.player,
                                             "x": args.x, "y": args.y}
        elif args.command == "motion":
            method, params = "input.motion", {"player": args.player, "gyro": args.gyro,
                                               "accel": args.accel, "delta_us": args.delta_us,
                                               "sensor": args.sensor}
        elif args.command == "analog-trigger":
            method, params = "input.trigger", {"player": args.player, "trigger": args.trigger,
                                                "value": args.value}
        elif args.command == "ring":
            method, params = "input.ring", {"player": args.player, "value": args.value}
        elif args.command == "touch":
            method, params = "input.touch", {"finger": args.finger, "state": args.state}
            if args.x is not None:
                params["x"] = args.x
            if args.y is not None:
                params["y"] = args.y
        if args.command in ("button", "stick", "motion", "touch", "analog-trigger", "ring"):
            params["lease_ms"] = args.lease_ms
        response = client.request(method, params)
        if args.wait and response.get("ok") and isinstance(response.get("result"), dict):
            job = response["result"].get("job")
            deadline = time.monotonic() + args.wait
            while job:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    response = {"ok": False, "error": {"code": "job_timeout", "message": "Job is still pending; inspect jobs.get and ui.tree", "job": job}}
                    break
                waiter = Client(args.socket, min(args.timeout, remaining))
                progress = waiter.request("jobs.get", {"job": job})
                if not progress.get("ok"):
                    response = progress
                    break
                result = progress["result"]
                if result["state"] in ("done", "error"):
                    response = result["response"]
                    response["job"] = job
                    break
                time.sleep(min(0.05, max(0, deadline - time.monotonic())))
        print_json(response)
        return 0 if response.get("ok") else 1
    except (OSError, ValueError, ControlError) as error:
        print_json({"ok": False, "error": {"code": "client_error", "message": str(error)}})
        return 2


if __name__ == "__main__":
    sys.exit(main())
