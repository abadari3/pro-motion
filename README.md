# webcam

Stream a USB webcam from a Raspberry Pi to a browser, with audio, at the lowest
latency the stack can manage. Single binary, one TCP port, no Python, no nginx,
no `mjpg-streamer`.

## What it does

- Reads MJPEG frames directly from V4L2 (zero-copy mmap → socket via `writev`).
- Captures PCM audio from the webcam's mic via ALSA.
- Serves an embedded HTML page over HTTP and a WebSocket on the same port.
- Browser decodes MJPEG to a canvas, plays audio via an AudioWorklet ring buffer,
  exposes both as a `MediaStream` on a `<video>` element so PiP, fullscreen, and
  AirPlay work.

Roughly 30–50 ms glass-to-glass on a LAN; Tailscale adds ~10–30ms.

## Hardware

- Raspberry Pi 3B+ or Pi Zero 2 W (any aarch64 Pi works).
- USB webcam that exposes MJPEG natively (tested with Logitech C270).
- Network reachability between the Pi and the viewing device.

## Build and run

The C++ is cross-compiled on a Mac via [Apple Container](https://github.com/apple/container).

```bash
make image      # one-time, builds the build container
make pi         # cross-compile -> ./build/webcam
make deploy     # scp the binary to the Pi
make run        # ssh + execute
```

For the audio thread to use real-time scheduling, run with `sudo ./webcam`.

## Viewing

Visit the Pi's address on port 8765:

```
http://<pi-host>:8765/
```

This works for video. Browsers (Safari especially) require a **secure context**
for AudioWorklet — for audio, serve the page over HTTPS. The simplest way is
[Tailscale serve](https://tailscale.com/kb/1242/tailscale-serve):

```bash
# on the Pi, one-time
tailscale serve --bg --https=443 http://localhost:8765
```

Then visit `https://<pi-hostname>.<your-tailnet>.ts.net/` from any device on
your tailnet.

## Wire format

Each WebSocket binary message:

```
[1 byte type][payload]

  0x00  MJPEG frame, raw V4L2 buffer
  0x01  PCM s16le mono @ 48 kHz, 480 samples (10 ms)
```

## Architecture

```
                        Pi                                       Browser
   ┌──────────────────────────────────────┐         ┌───────────────────────────┐
   │ /dev/video0 (V4L2, 1 buffer)         │         │   onmessage demuxes type  │
   │   └─DQBUF─→ mmap ptr ──┐             │         │      ┌────────┴────────┐  │
   │                        ├─writev()────┼─wss/────┤    0x00            0x01   │
   │ /dev/snd (ALSA capture)│             │         │      │              │     │
   │   └─readi() ───────────┘             │         │  patch DHT     AudioWorklet│
   │                                      │         │      │           ring buf  │
   │ embedded index.html ─────HTTP GET───→│         │  createImage     +rate ctl │
   └──────────────────────────────────────┘         │      └────┬─────┘     │   │
                                                    │           ▼           ▼   │
                                                    │      Canvas    audioDest  │
                                                    │           └────┬──────┘   │
                                                    │                ▼          │
                                                    │  <video> srcObject = stream│
                                                    └───────────────────────────┘
```

## Browser support

- Chrome / Edge: works on HTTP and HTTPS.
- Safari (macOS, iOS, iPadOS): works over HTTPS or `http://localhost`. Requires
  the page to be served from the same origin as the WebSocket (which the Pi
  binary handles automatically by serving both itself).
- Firefox: should work but untested.

## Files

- `src/main.cpp` — server (V4L2 + ALSA + WebSocket + embedded HTTP).
- `src/CMakeLists.txt` — build, also embeds `index.html` into a header.
- `index.html` — frontend. Edited file is baked into the binary at `make pi` time.
- `Containerfile` — Ubuntu 22.04 ARM64 with clang, cmake, libasound2-dev.
- `Makefile` — image / pi / deploy / run targets.
