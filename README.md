# Beam

![Beam, ready to cast a Stremio stream to a Samsung TV](docs/screenshot.png)

**Cast a stream to the TV on your network.**

Beam is a small desktop app for one job: take the stream playing on this
machine and play it on the TV — no Chromecast dongle, no HDMI cable across
the room. It finds DLNA TVs on your LAN, detects the Stremio stream VLC is
playing, and drives the TV's player (play, pause, resume, stop, volume, mute,
and seek where the TV allows it) from a keyboard-first window that follows
your theme and language. It can also mirror this machine's screen to the TV
as a live stream. The same work is available from the `beam` command
line.

## Why

Stremio's own TV apps skip older sets (Samsung Tizen before 2019, for
example), and its cast support dropped DLNA — the protocol those TVs speak.
So a perfectly good TV on the same network ends up unreachable from the
desktop. Beam fills that gap over plain DLNA AVTransport, the one language
the TV already understands.

## How it works

1. **Find the TV.** Beam sends an SSDP multicast search first. Many routers
   block client-to-client multicast, so when nobody answers it probes the
   subnet directly at the description URL Samsung TVs serve
   (`http://<host>:9197/dmr`) and reads the friendly name, model, and
   AVTransport control URL from there.
2. **Detect the stream.** Beam follows VLC and mpv over MPRIS
   (`org.mpris.MediaPlayer2`) on the session bus: the stream the player is on
   appears here on start, and switching episode, tab, or stream in the player
   updates the source immediately — no click, no polling. The **Detect from
   Stremio** button (and a `/proc` scan of the player's command line) remains
   as the fallback for a player with no MPRIS presence, and finds the same
   media: a Stremio streaming-server URL (`http://127.0.0.1:11470/...`), any
   other HTTP stream, a local file, or a playlist file, which becomes the
   queue described below. Any other direct URL (a remote `.m3u`/`.m3u8`
   playlist URL included) can be pasted into the field instead, a
   local file can be picked with **Cast a file…** (Beam serves it itself),
   and a web page URL (YouTube and friends) is resolved to its direct stream
   with `yt-dlp` before casting.
3. **Cast.** The TV must download the stream from this machine, so Beam
   rewrites `127.0.0.1` to this machine's LAN address. It first asks the
   server what it is sending — a HEAD request for its Content-Type and DLNA
   content features, which extensionless Stremio token URLs need — then
   sends `SetAVTransportURI` + `Play` with DIDL-Lite metadata naming that
   type. (Two Samsung quirks live here: metadata wrapped in CDATA is
   answered with error 714, and a plain `video/mp4` declaration is answered
   "not supported" — escaped XML text and the advertised profile name are
   what the TV accepts.) While the cast session is active, Beam polls the
   TV's transport state; if playback stops unexpectedly (the TV's player
   closes, the network drops), it re-issues `SetAVTransportURI` + `Play`
   for the same stream up to three times with backoff, showing
   "Reconnecting in …" meanwhile. Pressing **Stop** ends the session, and
   the watchdog never revives a stop you asked for. While a cast plays,
   Beam's position poll also remembers where it got to, per source and
   with the duration the TV reported, in the history file below. Casting
   the same source again then tries one best-effort Seek back to that
   spot: a TV that accepts it resumes there, and one that refuses Seek
   (the Samsung UN43NU7100 does) simply plays from the start and the
   saved position is dropped — as it is when the duration no longer
   matches, meaning the source changed under the same URL. When the TV
   instead rejects the format itself — a 714/716 answer to Set/Play, or a
   stop right after Play — Beam offers **Convert to MP4** in the same window;
   the click transcodes the original stream with `ffmpeg` to H.264 Main +
   AAC, serves the MP4 from Beam's own file server, and casts that.
   Converting is opt-in only, shows its progress, and can be cancelled. A
   `.m3u`/`.m3u8` source — a local path or `file://` URL typed in, a remote
   playlist URL, a file picked with **Cast a file…**, or a playlist file a
   detected player was handed — becomes the **Queue** shown under the
   transport controls and plays item by item: when the TV reports the
   current item stopped at its end, Beam casts the next item with a fresh
   `SetAVTransportURI` instead of replaying the finished one; at the last
   item it simply stops. Items can be played now, moved up or down, or
   removed in the list (the item on the TV cannot be removed while it
   plays); **Pause** pauses the current item and **Stop** stops the queue.
   A stop well before an item's end is still a drop, not an ending — the
   watchdog reconnects the same item as before.
   Subtitles and audio tracks have no standard DLNA switch, so what
   arrives is the container's business plus one Samsung extension. When
   the cast is a local file with an `.srt` companion beside it
   (`movie.srt`, or the first `movie.<lang>.srt` such as
   `movie.pt-br.srt`), Beam serves that caption too and offers it in the
   cast metadata the two ways Samsung sets read: a `text/srt` resource
   and `sec:CaptionInfoEx`, and it answers the caption URL on the video
   request itself when the TV asks with `getCaptionInfo.sec`. Only one
   caption can be offered that way, and only for local files — a remote
   stream (Stremio and friends) is cast exactly as before, embedded
   subtitles and all. Subtitles inside the file ride along untouched
   whenever the TV accepts the container, and choosing among embedded
   audio tracks stays with the TV's own player controls: AVTransport
   metadata has no audio-track selection to offer. **Convert to MP4**
   keeps the first video and first audio track only, so embedded
   subtitles and extra audio tracks do not survive a conversion.
   `.ass`/`.vtt` companions are not offered: no `sec:type` for them is
   attested on the UN43NU7100, so Beam does not guess.
4. **Skip the ritual next time.** Beam remembers the TVs it has found, the
   last 10 sources it successfully cast (URLs and files), and where each
   source's playback got to, in `history.json` in its app data folder
   (`~/.local/share/beam`). A known TV is preselected on open and checked
   directly at its saved address —
   by its mDNS name, then by scan, when the address stops answering — and
   the **Recent** list recasts a source with one click. **Clear** empties
   the list; a TV that no longer answers or a file that is gone stays listed
   marked unavailable.
5. **Cast the screen.** **Cast screen…** asks the XDG desktop portal which
   screen or window to share (its screencast dialog), reads that PipeWire
   stream with GStreamer's `pipewiresrc`, encodes it with libx264 at
   zerolatency (30 fps, a keyframe a second) into a continuous MPEG-TS
   stream, and serves it to the TV from the same port file casts use.
   ffmpeg has no PipeWire input device, so GStreamer is the bridge from
   the portal's node to the encoder; the codec is libx264 either way.
   Portal or encoder failures are reported in the window and end the cast
   without touching anything else.

Developed and tested against a Samsung UN43NU7100 (2018, Tizen). Any DLNA
MediaRenderer should work; containers and codecs the TV itself cannot decode
(MKV/HEVC/DTS on many sets) come back unsupported by the TV — there,
**Convert to MP4** transcodes the stream to a profile the set accepts, or
pick a different stream.

## Requirements

- A DLNA media renderer (TV) on the same network; no account anywhere.
- For Stremio detection: Stremio's stream opened in VLC or mpv locally.
- For screen casts: `xdg-desktop-portal` with a screencast backend (the
  Hyprland one on Wayland) and `gst-launch-1.0` with the PipeWire, x264
  and MPEG-TS plugins (`pipewiresrc`, `x264enc`, `mpegtsmux`).
- `ffmpeg` (and `ffprobe`, for conversion progress) only when you use
  **Convert to MP4** on a stream the TV rejects.
- A firewall rule letting the TV reach this machine's streaming port,
  restricted to the TV's address:

  ```bash
  sudo ufw allow from <tv-ip> to any port 11470 proto tcp   # Stremio server
  sudo ufw allow from <tv-ip> to any port 18081 proto tcp   # Beam file casts and screen casts
  ```

## Usage

1. Play something in Stremio and open it in an external player (VLC).
   To mirror the screen instead — any app, a presentation, a browser tab —
   press **Cast screen…**, pick the screen or window in the portal's
   dialog, and the TV shows it live a second or so behind. **Stop** ends
   the capture and the serving with it.
2. Open Beam. It selects a TV it already knows, when there is one, and
   detects the stream on start.
3. Press **Cast** (or `Space`). Pause/resume and stop follow from there,
   along with the TV's volume and mute, and a progress bar showing the
   current position and duration while it plays. Dragging the bar seeks —
   but only on TVs that accept Seek: Beam checks once per playback, and a
   TV that refuses (the Samsung UN43NU7100 does) still shows the position
   with dragging disabled. To cast something from last time instead, press
   **Cast** beside it under **Recent**.

### Command line

For scripts and agents; every command takes `--json` and exits 0 or 1.

| Command | What it does |
| --- | --- |
| `beam check` | Scan for a DLNA TV; exit 1 when none answers |
| `beam source` | Print the Stremio stream VLC is playing |
| `beam cast <url> [--convert]` | Play a URL on the TV (detects the stream when omitted); `--convert` transcodes a format-rejected stream to MP4 with ffmpeg first; a `.m3u`/`.m3u8` file or URL casts item by item as a queue and this process stays alive advancing it; a local media file's same-name `.srt` companion is offered automatically |
| `beam cast-screen` | Cast the screen to the TV (portal picker; Ctrl+C stops) |
| `beam pause` | Pause or resume playback |
| `beam stop` | Stop playback |
| `beam status` | Report the TV's playback state, position, duration and volume |
| `beam volume <0-100>` | Set the TV's volume |
| `beam mute` / `beam unmute` | Mute or unmute the TV |
| `beam seek <seconds\|HH:MM:SS>` | Seek to a position (fails on TVs that refuse Seek) |

`--tv <description-url>` skips the scan when you already know the TV, e.g.
`beam status --tv http://192.168.1.11:9197/dmr`.

## Shortcuts

| Keys | Action |
| --- | --- |
| `Space` | Cast, or pause and resume |
| `Ctrl+D` | Detect the Stremio stream |
| `Ctrl+R` | Scan for TVs |
| `M` | Mute or unmute |
| `A` | Turn auto-cast on or off |
| `?` | Show or hide the shortcuts |
| `Q` | Quit |

## Troubleshooting

- **"No TV found on this network."** The TV must be on and on the same
  network (check its network status screen). Samsung TVs in deep standby
  drop Wi-Fi; leave the TV on and press **Scan** again. If your router has
  client isolation enabled, Beam cannot reach the TV at all — disable it or
  it will never appear.
- **"The TV returned error 714."** The TV rejected the stream's declared
  type. Current Beam probes the server's real Content-Type; if you see this,
  the stream server is not answering HEAD — file an issue with the stream's
  container.
- **The TV says the resource is not supported.** That is the TV's player
  rejecting the file itself (codec/container it cannot decode), not the
  cast. Press **Convert to MP4** in the window (or re-run the CLI cast with
  `--convert`) to transcode the stream to H.264/AAC MP4 and cast that, or
  choose another stream of the same title — MP4/H.264 with AAC is the
  safest bet on older sets.
- **"No Stremio stream is playing in VLC or mpv."** The stream must be open
  in an external player (Stremio's internal player exposes its URL neither
  over MPRIS nor in the process list). Open it externally; Beam picks it up
  as the player reports it, or press **Detect from Stremio**.
- **The progress bar shows the position but won't drag.** That TV refuses
  Seek — the Samsung UN43NU7100 does. Beam probes Seek once per playback
  (by seeking to the current position) and disables dragging when the TV
  answers with an error; use the TV's own controls to move in the stream.
  The same refusal applies to resuming: casting the same source again
  tries to seek back to where playback stopped, a refusing TV just starts
  from the beginning, and the saved position is dropped.
  The volume slider likewise stays disabled on a TV with no
  RenderingControl service in its description.
- **A saved TV shows as unavailable.** It did not answer at its saved
  address or its mDNS name. Turn it on, confirm it is on the same network,
  and press **Scan**; a TV found again at a new address updates its saved
  entry.
- **"That playlist is empty or could not be read."** The `.m3u` source had
  no playable entries (or, for a URL, could not be fetched). Check the file
  or link — relative entries resolve against the playlist's own folder or
  URL — and cast again.
- **The queue does not advance.** Beam advances when the TV stops an item
  at (or near) its reported end; a TV that reports no duration advances
  once playback ran past the first seconds. A stop well before the end
  reconnects the same item instead.
- **No subtitles on the TV.** For a local file, the `.srt` must sit beside
  the movie sharing its base name (`movie.srt`, or `movie.pt.srt`); Beam
  offers that one caption automatically. Embedded subtitles show only when
  the TV accepts the container, and **Convert to MP4** drops them (extra
  audio tracks too — first audio track only survives). A remote stream
  carries whatever its server sends. Some sets also need captions enabled
  from the TV remote itself.
- **Playback starts then stops.** The TV downloads from this machine; keep
  Stremio (and its streaming server) running while watching, and keep this
  machine awake. Check the firewall rule above if the TV never connects.
- **"Screen capture is unavailable or failed."** The screencast portal or
  the GStreamer pipeline could not start. Check that `xdg-desktop-portal`
  has a screencast backend for your session (Hyprland's on Wayland) and
  that `gst-launch-1.0` has the `pipewiresrc`, `x264enc` and `mpegtsmux`
  elements (`gst-inspect-1.0 pipewiresrc`). Cancelling the portal's dialog
  instead reports "Screen cast cancelled." and leaves everything stopped.

## Development

On Arch/Omarchy everything needed is already present (`cmake`, a C++
compiler, Qt 6 base/declarative/svg/wayland modules):

```bash
./bin/build                       # cmake into build/
./bin/test                        # build + run the test suite offscreen
cmake --install build --prefix ~/.local   # install for this user (launcher)
```

The logic lives in `src/backend.{h,cpp}` (discovery, stream detection, the
DLNA calls, the pure helpers for metadata/SOAP building and playlist
parsing, and the queue a playlist source becomes), with
`src/dbusmpriswatcher.{h,cpp}` following VLC/mpv over MPRIS behind the
`src/mpriswatcher.h` seam tests fake, screen casts split across
`src/portalscreencapturer.{h,cpp}` (the portal picker, behind
`src/screencapturer.h`), `src/gstscreenencoder.{h,cpp}` (the encoding
pipeline, behind `src/screenencoder.h`) and `src/liveserver.{h,cpp}`
(serving the live TS), and `src/history.{h,cpp}` (saved TVs,
recent sources and playback positions, one JSON file saved atomically), and
`src/ffmpegtranscoder.{h,cpp}` behind the `src/transcoder.h` seam (the
ffmpeg conversion a codec rejection offers); `src/Main.qml`
is layout and keys only, and `src/main.cpp` carries the CLI. Tests drive the
real window against a fake DLNA renderer, plus the theme/translator and the
i18n catalogs (`en.json` is the source list; `da` and `pt` ship complete).

Beam is packaged for Omarchy via
[`omacom/omarchy-pkgs`](https://github.com/omacom/omarchy-pkgs) — the recipe
in `pkgbuilds/beam` builds each `v*` release tarball, so new releases become
package updates on their own.

## License

MIT — see [LICENSE](LICENSE).
