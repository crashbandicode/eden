#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Attach to an opt-in Eden control socket using only the Python standard library."""

import argparse
import json
import math
import os
import secrets
import socket
import subprocess
import sys
import tempfile
import time
import uuid


MAX_RESPONSE = 16 * 1024 * 1024
PIPE_PREFIX = "\\\\.\\pipe\\"
TCP_PREFIX = "tcp:"
ANDROID_PACKAGE = "dev.eden.eden_emulator"
ANDROID_ACTIVITY = "org.yuzu.yuzu_emu.control.ControlLaunchActivity"  # DUMP-guarded: only adb shell/root start it
ANDROID_EXTRA = "dev.eden.control.socket"
ANDROID_SOCKET_PREFIX = "eden-control."


class ControlError(Exception):
    pass


def endpoint(path):
    """Where Eden's QLocalServer listens for --control-socket PATH: a Unix socket file, or on Windows the named pipe
    \\\\.\\pipe\\PATH (Qt prefixes any name that is not already a pipe path). The pipe keeps Qt's owner-only rights.
    Two more forms reach Android seats: "tcp:PORT" (an adb forward on 127.0.0.1, Windows hosts) and "@NAME" (a Linux
    abstract socket, as the Android app listens; used by the tests)."""
    path = os.fspath(path)
    if path.startswith(TCP_PREFIX) or path.startswith("@"):
        return path
    if os.name == "nt" and not path.startswith(PIPE_PREFIX):
        return PIPE_PREFIX + path
    return path


def _connect(path, timeout):
    """A connected stream socket for a Unix socket path, "@NAME" (abstract) or "tcp:PORT" (loopback only)."""
    if path.startswith(TCP_PREFIX):
        port = int(path[len(TCP_PREFIX):])
        if not 0 < port < 65536:
            raise ValueError("tcp port out of range")
        sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        return sock
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        sock.settimeout(timeout)
        sock.connect("\0" + path[1:] if path.startswith("@") else path)
    except BaseException:
        sock.close()
        raise
    return sock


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
        with _connect(self.path, self.timeout) as sock:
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


class AndroidSeat:
    """An Eden Android seat reached over adb, so a call to it looks like a call to a desktop seat.

    The device is the adb transport the caller names (`adb -t`); its serial is never read or printed. app-start sends
    the start intent with a fresh nonce (the app then listens on the abstract socket eden-control.NONCE and accepts
    only the shell user, root and itself) and forwards a private local endpoint to it: a socket file in a 0700
    directory on Linux/macOS, 127.0.0.1:PORT on Windows. app-stop stops the game through the socket, force-stops the
    app and removes the forward. adb output is never printed (it can name the device)."""

    def __init__(self, transport, adb="adb", adb_port=5037, package=ANDROID_PACKAGE, seat="android"):
        if not str(transport).isdigit():
            raise ValueError("--android takes the adb transport id (adb devices -l: transport_id)")
        if not seat.replace("-", "").replace("_", "").isalnum():
            raise ValueError("--seat may hold letters, digits, - and _ only")
        self.transport = str(transport)
        self.adb_path = adb
        self.adb_port = int(adb_port)
        self.package = package
        self.seat = seat
        base = os.environ.get("XDG_RUNTIME_DIR") or os.path.join(tempfile.gettempdir(), f"edenctl-{os.getuid()}"
                                                                   if hasattr(os, "getuid") else "edenctl")
        self.directory = os.path.join(base, "edenctl")
        self.state_path = os.path.join(self.directory, f"{seat}-t{self.transport}.json")

    def adb(self, *args, timeout=30):
        command = [self.adb_path, "-P", str(self.adb_port), "-t", self.transport, *args]
        result = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
        if result.returncode != 0:
            raise ControlError(f"adb {args[0]} failed (exit {result.returncode})")
        return result.stdout

    def _state(self):
        try:
            with open(self.state_path, encoding="utf-8") as file:
                return json.load(file)
        except FileNotFoundError:
            return None

    def endpoint(self):
        state = self._state()
        if not state:
            raise ControlError("no control forward for this seat; run app-start first")
        return state["local"]

    def start(self, timeout=60.0):
        if self._state():
            raise ControlError("this seat already has a control forward; run app-stop first")
        os.makedirs(self.directory, mode=0o700, exist_ok=True)
        os.chmod(self.directory, 0o700)
        # A fresh process, so the start intent reaches MainActivity.onCreate (it is the only way to turn control on).
        self.adb("shell", "am", "force-stop", self.package)
        nonce = secrets.token_hex(12)
        remote = "localabstract:" + ANDROID_SOCKET_PREFIX + nonce
        self.adb("shell", "am", "start", "-W", "-n", f"{self.package}/{ANDROID_ACTIVITY}",
                 "--es", ANDROID_EXTRA, nonce, timeout=timeout)
        if os.name == "nt":
            port = self.adb("forward", "tcp:0", remote).strip()
            if not port.isdigit():
                raise ControlError("adb forward did not return a port")
            local, spec = TCP_PREFIX + port, "tcp:" + port
        else:
            local = os.path.join(self.directory, f"{self.seat}-t{self.transport}.sock")
            if os.path.exists(local):
                os.unlink(local)
            spec = "localfilesystem:" + local
            self.adb("forward", spec, remote)
        state = {"local": local, "spec": spec}
        descriptor = os.open(self.state_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(descriptor, "w", encoding="utf-8") as file:
            json.dump(state, file)
        deadline = time.monotonic() + timeout
        while True:
            try:
                response = Client(local, 2.0).request("ping")
                if response.get("ok"):
                    return {"ok": True, "result": {"endpoint": local, "ping": response["result"]}}
            except (OSError, ControlError, ValueError):
                pass
            if time.monotonic() >= deadline:
                raise ControlError("the app did not answer on its control socket")
            time.sleep(0.25)

    @property
    def files_dir(self):
        """The app's own external files directory: recordings and the control log live here."""
        return f"/storage/emulated/0/Android/data/{self.package}/files"

    def recording_path(self, name):
        """A bare file name becomes files/recordings/NAME on the phone; an absolute phone path is kept."""
        return name if name.startswith("/") else f"{self.files_dir}/recordings/{os.path.basename(name)}"

    def pull(self, remote, local):
        """Copies one of the app's own files (recordings, control log) to this computer."""
        remote = self.recording_path(remote)
        if not remote.startswith(self.files_dir + "/") or "/../" in remote:
            raise ControlError("pull reads only the app's own files directory")
        self.adb("pull", remote, os.path.abspath(local), timeout=600)
        return {"ok": True, "result": {"local": os.path.abspath(local), "bytes": os.path.getsize(local)}}

    def stop(self, timeout=30.0):
        state = self._state()
        stopped_game = False
        if state:
            try:
                client = Client(state["local"], 5.0)
                status = client.request("status")
                if status.get("ok") and status["result"].get("powered_on"):
                    job = client.request("game.stop").get("result", {}).get("job")
                    deadline = time.monotonic() + timeout
                    while job and time.monotonic() < deadline:
                        result = client.request("jobs.get", {"job": job}).get("result", {})
                        if result.get("state") in ("done", "error"):
                            stopped_game = result.get("state") == "done"
                            break
                        time.sleep(0.2)
            except (OSError, ControlError, ValueError):
                pass
        self.adb("shell", "am", "force-stop", self.package)
        if state:
            try:
                self.adb("forward", "--remove", state["spec"])
            except ControlError:
                pass
            if not state["local"].startswith(TCP_PREFIX) and os.path.exists(state["local"]):
                os.unlink(state["local"])
            os.unlink(self.state_path)
        return {"ok": True, "result": {"game_stopped": stopped_game, "force_stopped": True}}


def load_game(client, game, wait):
    """game.load, retried while the app's game list is still loading, then wait for its job (game powered on)."""
    deadline = time.monotonic() + wait
    while True:
        response = client.request("game.load", {"path": game})
        job = response.get("result", {}).get("job") if response.get("ok") else None
        while job:
            result = client.request("jobs.get", {"job": job})
            if not result.get("ok"):
                return result
            if result["result"]["state"] in ("done", "error"):
                response = result["result"]["response"]
                break
            if time.monotonic() >= deadline:
                return {"ok": False, "error": {"code": "job_timeout", "message": "game.load is still pending",
                                               "job": job}}
            time.sleep(0.25)
        if response.get("ok") or response.get("error", {}).get("code") != "not_ready" or time.monotonic() >= deadline:
            return response
        time.sleep(0.5)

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
    parser.add_argument("--android", metavar="TRANSPORT",
                        help="an Eden Android seat: the adb transport id; edenctl starts, forwards and stops it")
    parser.add_argument("--adb", default=os.environ.get("EDEN_ADB", "adb"), help="adb executable (Android seats)")
    parser.add_argument("--adb-port", type=int, default=5037, help="adb server port (Android seats, default 5037)")
    parser.add_argument("--seat", default="android", help="local name of the Android seat's forward (default android)")
    parser.add_argument("--package", default=os.environ.get("EDEN_ANDROID_PACKAGE", ANDROID_PACKAGE),
                        help="the Eden app id on the phone, e.g. dev.eden.eden_emulator.relWithDebInfo")
    commands = parser.add_subparsers(dest="command", required=True)
    app_start = commands.add_parser("app-start", help="Android: start Eden with control on and forward its socket")
    app_start.add_argument("--game", help="then game.load this game (its listed path or program id)")
    commands.add_parser("app-stop", help="Android: game.stop, force-stop Eden and remove the forward")
    pull = commands.add_parser("pull", help="Android: copy a recording (or the control log) from the app's files")
    pull.add_argument("remote", help="a bare recording name (files/recordings/NAME) or an absolute phone path")
    pull.add_argument("local")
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
    record_start.add_argument("--take-id", help="the take this clip belongs to; echoed by recording.status")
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
    if args.command in ("app-start", "app-stop", "pull") and not args.android:
        parser.error(args.command + " needs --android TRANSPORT")
    if not args.socket and not args.android:
        parser.error("--socket, EDEN_CONTROL_SOCKET or --android is required")
    try:
        if args.android:
            seat = AndroidSeat(args.android, args.adb, args.adb_port, package=args.package, seat=args.seat)
            if args.command == "app-start":
                response = seat.start()
                if args.game:
                    response = load_game(Client(seat.endpoint(), args.timeout), args.game, max(args.wait, 120))
                print_json(response)
                return 0 if response.get("ok") else 1
            if args.command == "app-stop":
                print_json(seat.stop())
                return 0
            if args.command == "pull":
                print_json(seat.pull(args.remote, args.local))
                return 0
            if args.command == "recording" and args.record_command == "start":
                args.path = seat.recording_path(args.path)
            args.socket = seat.endpoint()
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
                for key in ("format", "fps", "width", "duration_ms", "bitrate_kbps", "take_id"):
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
