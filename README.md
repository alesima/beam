# Beam

![Beam, ready to cast to a Samsung TV](docs/screenshot.png)

Cast a stream to the TV on your network. Beam does one job: find the DLNA
media renderer on your LAN and play a URL on it — typically a Stremio stream,
which it detects from the VLC (or mpv) process Stremio launches, rewrites from
`127.0.0.1` to this machine's LAN address, and sends to the TV.

## How it works

- **Find the TV.** SSDP multicast first; when the router blocks
  client-to-client multicast (many do), Beam probes the subnet directly at
  the description URL Samsung TVs serve (`http://<host>:9197/dmr`) and reads
  its friendly name, model, and AVTransport control URL.
- **Detect the stream.** Beam scans `/proc` for a VLC/mpv process carrying a
  Stremio streaming-server URL (`http://127.0.0.1:11470/...`). Any other URL
  can be pasted into the field instead.
- **Cast.** Beam asks the server what it is sending (a HEAD request for its
  Content-Type and DLNA content features — extensionless Stremio token URLs
  need this), builds DIDL-Lite metadata naming that type, and calls
  `SetAVTransportURI` + `Play`. Samsung's player rejects metadata wrapped in
  CDATA with error 714, so the metadata goes out as escaped XML text.

The TV downloads the stream from this machine, so your firewall must let the
TV reach the streaming port. Restrict it to the TV's address:

```bash
sudo ufw allow from <tv-ip> to any port 11470 proto tcp
```

Developed and tested against a Samsung UN43NU7100 (2018, Tizen). Any DLNA
MediaRenderer should work; containers and codecs the TV cannot decode
(MKV/HEVC/DTS on many sets) still come back as unsupported by the TV itself —
pick a different stream in that case.

## Usage

1. Play something in Stremio and open it in an external player (VLC).
2. Open Beam. It scans for the TV on start and detects the Stremio stream.
3. **Cast** (or press `Space`). **Pause**/**Resume** and **Stop** drive the TV
   from Beam afterwards.

Any stream URL works too: paste it into the field and press Cast.

### Command line

For scripts and agents; every command takes `--json` and exits 0 or 1.

| Command | What it does |
| --- | --- |
| `beam check` | Scan for a DLNA TV; exit 1 when none answers |
| `beam source` | Print the Stremio stream VLC is playing |
| `beam cast <url>` | Play a URL on the TV (detects the stream when omitted) |
| `beam pause` | Pause or resume playback |
| `beam stop` | Stop playback |
| `beam status` | Report the TV's playback state |

`--tv <description-url>` skips the scan when you already know the TV, e.g.
`beam status --tv http://192.168.1.11:9197/dmr`.

## Shortcuts

| Keys | Action |
| --- | --- |
| `Space` | Cast, or pause and resume |
| `Ctrl+D` | Detect the Stremio stream |
| `Ctrl+R` | Scan for TVs |
| `?` | Show or hide the shortcuts |
| `Q` | Quit |

## Build

On Arch/Omarchy everything needed is already installed (`cmake`, a C++
compiler, Qt 6 base/declarative/multimedia/svg/wayland modules, `ffmpeg`):

```bash
./bin/build
./bin/test
cmake --install build --prefix ~/.local   # puts Beam in the app launcher
```

## License

MIT — see [LICENSE](LICENSE).
