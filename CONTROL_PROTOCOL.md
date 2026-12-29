# Working contract for implementation and review

Local JSON lines, one request per line:
`{"id":"arbitrary-json-id","method":"ui.tree","params":{}}`.
Response `{"id":...,"ok":true,"result":...}` or
`{"id":...,"ok":false,"error":{"code":"...","message":"..."}}`.
Requests <=1 MiB; responses <=16 MiB. Strict types and finite numeric values.

Qt server in `src/yuzu/control_server.{h,cpp}` (independent of emulator core):
`class ControlServer : public QObject` with
- `bool Listen(const QString& socket, const QString& log_path, QString* error)`
- `void SetHandler(std::function<QJsonObject(const QString&, const QJsonObject&)> handler)`
- `QJsonObject Enqueue(const QString& method, std::function<QJsonObject()> operation)`
  returns an ok envelope containing accepted/job id; operation later returns an envelope.
- `static QJsonObject Success(const QJsonValue& result = QJsonObject{})`
- `static QJsonObject Error(const QString& code, const QString& message)`

Root primary owns `main.cpp`, `main_window.h`, CMake integration,
`control_adapter.{h,cpp}` (friend adapter to MainWindow), Python tools and build.
Fable reviewed the server and Qt tests; Grok reviewed input/HID wiring and tests.

Server provides ping, schema, ui.tree/actions/trigger/click/set/key/context/items/select,
ui.close, ui.screenshot, jobs.list/get. Selectors support a session object id or unique objectName.
Tree includes IDs, parent IDs, class, objectName, visible/enabled, text, properties,
supported operations. All widgets and associated QActions, including open context menus.
Dynamic object IDs must not alias a new object after destruction. Validate all UI mutations,
normal enabled and modal state. Open dialogs stay controllable. Nonnative dialogs in
automation mode. Deferred jobs report running/done/error; no waiting for dialog closure
before sending acceptance. Do not bind TCP or remove a live socket.

For the Qt frontend, both `status.result.applet` and `ui.screenshot.result.applet` are null
or describe the foreground HLE applet at the time of the request. The object contains
`kind`, `since_ms` (Unix epoch milliseconds), `since_frame` (emulated VI vsync count at
show), `actions`, and `accepts_text`. Keyboard modes are `normal`, `inline` and
`text_check`. Keyboard fields include `header`, `guide`, `sub`, `min_length`,
and `max_length`; a text-check dialog also reports its message in `text`. Errors report
the canonical `error_code` and displayed `title` and `text`. Controller, profile
and embedded web applets report `controller`, `profile` and `web` respectively.

`applet.respond` takes `{"action":"ok"|"cancel","text"?:string}`. Text applies to an
OK response for a normal or inline keyboard. Omitting it submits the current input.
Success returns `{kind,action}` after dispatching the frontend callback. The next status
reflects any subsequent guest text check. Invalid parameters return `invalid_params`;
`no_applet`, `applet_response_rejected` and `modal_active` describe unavailable responses.
A keyboard stays in `status` with `response_pending: true` and empty actions while the
guest checks or completes a submission. A silent rejection restores input. The web
`loading` mode reports an empty actions list while ROMFS extraction completes.

`renderer.screenshot` takes `{"path":"/absolute/output.png"}` and returns an accepted
job ID. The completed result contains `path`, device-pixel `width` and `height`,
`backend: "renderer"` and the applet snapshot taken when requesting the frame. The PNG
contains only the renderer's guest layer, using the frontend's screenshot resolution.
The next frame is requested without pausing emulation. No running renderer yields
`not_running`, a competing request yields `busy`, failure to read or save yields
`capture_failed`, and a five-second frame/encoding deadline yields `capture_timeout`.
The output is published atomically on successful encoding. Qt captures use `ui.screenshot`.

The existing `modal` flag remains the Qt modal state. Guest-rendered LLE applets and
external host browser windows have no Qt applet record.

While a control socket is listening, Eden ignores the controller combo of the Cheat Overlay hotkey (default L3+R3, an
ordinary in-game press), so driver chords reach the game. The keyboard shortcut and the View menu still toggle it.

Adapter provides status, game.load/pause/resume/stop, settings.list/get/set/save,
log.filter, input.* and optional renderer screenshot. Handler returns error unknown_method
when unsupported. Core/settings commands are unavailable until MainWindow is constructed;
generic Qt server starts before construction for startup dialogs.

CLI implemented at tools/edenctl.py with generic call and JSON-line attach. On Windows, Qt listens on the named
pipe `\\.\pipe\NAME` with owner-only rights. edenctl and tests/control then use the pipe and prefix a plain name as
Qt does. On Unix they use the socket file. Convenience
input.button params: player 0..9, button name, state press/release/tap, duration_ms;
input.stick: player, stick left/right, x/y; input.motion (left/right/both);
input.trigger; input.ring; input.touch; input.reset; input.state.
Button tap and held inputs must expire via bounded lease, without later timer releasing a
newer press (one replaceable deadline per input). Runtime data changes on GUI thread. Discover input names,
axis ranges and sensor units in schema. Reset injected inputs on shutdown/expiry.

Bounded Linux launcher tools/eden-run.py uses systemd user cgroup MemoryMax (8 GiB default),
MemorySwapMax=0, RuntimeMaxSec (600s), TimeoutStopSec=5; external ping watchdog (startup90s,
hang30s). Cgroup catches descendants, survives supervisor loss with hard lifetime cap.
Logs rotate, latest screenshot optional, manifest and process/service diagnostics retained.

Build dependencies available without root under /home/intpa/eden-build-deps/root;
runner `/usr/bin/python3 /home/intpa/eden-build-deps/run.py COMMAND ARGS...` sets env.
Full Eden build succeeded with one compiler job and a 4 GiB cgroup cap.
Standalone Qt tests may use root/usr CMAKE_PREFIX_PATH and runner for relocated Qt.

## Room by code

`room.create`, `room.code`, `room.join{code}`, `room.status` and `room.leave` drive
the Direct Connection (P2P) window through its own functions on the GUI thread
(Ruling 1328). The server keeps the policy and secrecy in `control_server.cpp` against
a `RoomControl` interface. Eden implements it in `control_adapter.cpp` with
`P2PRoomWindow::Control*`; the test fixture provides its own room. This is UI-layer
code only.

- Create and join return a job; status and code answer at once.
- `room.code` answers only the creator, and only while the code is valid.
- The control log keeps only the method name and error code for `room.*`.
- Refusals use fixed texts.
- Widgets with the `edenControlSecret` property are redacted in `ui.tree` and `ui.set`.

See [CLI control](docs/user/CLIControl.md#room-by-code).

## GIF recording

`recording.start`, `recording.stop`, and `recording.status` capture game GIFs or H.264 MP4s.
See [GIF recording](docs/user/GIFRecording.md) for GUI and CLI usage, limits, and output semantics.

## Input macros

`macro.record`, `macro.marker`, `macro.record_from`, and `macro.stop` create named
input recordings and independent branches. `macro.play` starts playback immediately
by name or absolute file path; `macro.status` reports its progress. `macro.list`,
`macro.inspect`, `macro.bind`, and `macro.shortcuts` manage the library and keyboard
and gamepad bindings. These methods are separate from GIF `recording.*` methods.
See [Input macros](docs/user/InputMacros.md) for GUI/CLI examples and frame timing.

## Android

The Android app answers the same JSON lines (shared Qt-free code in `src/frontend_common/control`:
envelope, limits, jobs, `ping`, `schema`, `jobs.*`, `room.*`; the app adds `status` and `game.*`).

- Off unless the start intent carries `--es dev.eden.control.socket NONCE`; then the app listens on the
  abstract Unix socket `eden-control.NONCE` only. No TCP listener, nothing exported.
- Every connection is checked with `SO_PEERCRED`: the shell user (adbd, which carries `adb forward`), root
  and the app itself are served; any other uid is closed before a byte is read (log line `peer_refused`).
- `room.*` call the room dialog's own button code (`P2PRoomActions`); `game.pause/resume/stop` press the
  in-game menu's items; `game.load` launches a game of the game list as a tap does.
- The control log is `Android/data/<package>/files/control/control.jsonl` (owner-only; same lines as the desktop).
- `tools/edenctl.py --android TRANSPORT app-start [--game G]` force-stops and starts the app with a fresh
  nonce and forwards a private local endpoint; every other command then works as on the desktop;
  `app-stop` stops the game, force-stops the app and removes the forward.
- Tests: `src/tests/control/posix` (fixture of the shared stack) with `test_posix_control.py`, which runs the
  desktop's room tests unchanged; `test_android_control.py` against a phone.