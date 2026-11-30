# Record a GIF

While a game is running, choose **Tools → Record GIF…**, choose a new `.gif`
filename, and play. Choose **Stop GIF Recording** in the same menu to save early.
The GUI records up to 30 seconds at 10 fps and 640 pixels wide. Recording also
finishes when the game stops or Eden closes normally.

GIFs contain the rendered game image, without desktop windows or emulator menus.
They loop indefinitely and have no audio. GIF's 256-color palette can produce
color banding. Capture adds GPU readback work; reduce the size or frame rate if
the game slows down. Keep the game window visible; a hidden/minimized Vulkan window
may not produce frames. Frames are skipped when capture/encoding cannot keep up;
their timestamps preserve playback speed. Memory use is bounded independently
of recording duration. Paused time appears as a held frame and counts toward
the duration limit.

Existing output files are refused. The output directory must exist. A file
becomes available only after successful finalization; an empty recording or
write failure does not publish an incomplete GIF. A forced process termination
cannot finalize a recording.

## CLI

Start Eden with its existing opt-in `--control-socket` option, then use:

```text
python tools/edenctl.py --socket /absolute/eden.sock recording start /absolute/clip.gif --fps 15 --width 640 --duration-ms 10000
python tools/edenctl.py --socket /absolute/eden.sock recording status
python tools/edenctl.py --socket /absolute/eden.sock recording stop
```

The path is on the **Eden host**. The equivalent JSON-lines methods work through
the Windows control named pipe as well:

```json
{"id":1,"method":"recording.start","params":{"path":"C:/Eden/clips/match.gif","fps":15,"width":640,"duration_ms":10000}}
{"id":2,"method":"recording.status","params":{}}
{"id":3,"method":"recording.stop","params":{}}
```

On Windows, PowerShell 7's client sends those methods directly. For Eden launched
with `--control-socket \\.\pipe\eden-control`:

```powershell
./tools/edenctl.ps1 -Method recording.start -ParamsJson '{"path":"C:/Eden/clips/match.gif","duration_ms":10000}'
./tools/edenctl.ps1 -Method recording.status
./tools/edenctl.ps1 -Method recording.stop
```

Use `-PipeName` if you chose a different pipe name.

`start` accepts integer `fps` (1–30, default 10), `width` (160–1280, default 640),
and `duration_ms` (100–120000, default 30000). The height follows the game's
configured aspect ratio. Start requires a running game that has finished loading.
Only one recording can run at once. `stop` is idempotent.

Status reports `state` (`idle`, `recording`, `finished`, or `error`), `path`,
`frames`, `dropped_frames`, `elapsed_ms`, `duration_ms`, `fps`, `width`, `height`,
`source_width`, `source_height`, `format`, `encoder`, and `error`. Check `state`
and `error` after stopping or reaching the limit; successful acceptance of a
start command does not guarantee that later disk writes succeed. GUI and CLI
controls operate the same recording.

## MP4 recording

The control API and CLI also support H.264 MP4; the GUI menu records GIF only.
For example:

```text
python tools/edenctl.py --socket /absolute/eden.sock recording start /absolute/clip.mp4 --format mp4 --fps 60 --width 1920 --duration-ms 30000 --bitrate-kbps 16000
```

Set `format` to `mp4` and supply an absolute `.mp4` path. MP4 `fps` is 1–60
(default 60), `width` is even and 160–1920 (default 1920), and `duration_ms` is
100–600000 (default 30000). `bitrate_kbps` is 500–50000 when specified; omitted
means automatic. Height follows the configured aspect ratio, rounded down to an
even number. Existing output files are refused.

Windows tries hardware Media Foundation encoders first. On both platforms,
libavcodec tries available hardware encoders in `h264_vaapi`, `h264_nvenc`,
`h264_amf` order. If hardware cannot open, Windows tries its Media Foundation
software encoder before the common `libx264` fallback. A build whose FFmpeg
has no H.264 encoder reports an error at start if no other encoder is available.
`format` and `encoder` in status identify the recording format and selected
encoder; GIF reports `gif` as its encoder. Before any take, format is `gif`
and encoder is empty.

The recorder captures Eden's composed game image before the desktop sees it,
scaling the game area to the requested dimensions. It does not capture other
desktop windows. While an MP4 is recording, Eden's own software keyboard is
composited into the picture while it is open, including the text being entered;
the recording returns to the game image when the keyboard closes. `source_width`
x `source_height` is the size of the game
picture in the latest completed readback (both zero before the first). On Vulkan,
if either dimension is smaller than its output dimension, that frame was enlarged.
OpenGL MP4 and GIF copy an offscreen picture rendered at the requested size.
After a resize the fields describe the latest copy, not the whole take. Frame
durations follow presentation timing up to the requested fps. The first picture covers any delay from take
start to first presentation.
`frames` counts written access units; `dropped_frames` counts frames accepted
by the pacer but lost because no capture slot was free or they were abandoned
at stop. MP4 has no audio.
