# Webcam streaming server

Single C++ binary on a Raspberry Pi that captures MJPEG from a USB webcam, captures
PCM audio from the same device, and serves both an HTML page and a WebSocket on one
TCP port. Browser decodes and plays. Goal: lowest possible latency.

## Build and deploy

The C++ is cross-compiled inside an Apple Container running Ubuntu 22.04 ARM64.
The binary is a static-ish ELF that runs unchanged on a Pi 3B+ or Pi Zero 2 W
(both Cortex-A53). No code runs on the Mac at runtime.

```
make image        # one-time, build the container with clang/cmake/libasound2-dev
make pi           # compile inside the container -> ./build/webcam (aarch64)
make deploy       # scp ./build/webcam to ananda@raspberrypi.local
make run          # ssh -t and run it
```

The Makefile passes `CONTAINER ?= container` so you can override with `podman`/`docker`.

## index.html is embedded into the binary at build time

CMake does `file(READ ../index.html)` and `file(WRITE index_html.h)` to generate a
header containing the HTML as a raw string literal (delimiter `__webcam_html__`).
**Editing index.html alone does nothing** — you must `make pi && make deploy` for
changes to land on the Pi. Symptom: refresh shows the old behavior.

For rapid frontend iteration, run `python3 -m http.server 8080` from the project
directory and open `http://localhost:8080/?host=<pi-host>`. The `?host=` query
param redirects the WebSocket at the Pi while the HTML is served from the Mac.

## Wire format

Every WebSocket binary message is `[1 byte type][payload]`:
- `0x00`: one MJPEG frame, raw V4L2 buffer contents (browser injects standard
  Huffman tables; UVC cameras ship without them).
- `0x01`: one PCM chunk, signed 16-bit little-endian, mono, 48kHz, 480 samples (10ms).

WebSocket framing is hand-rolled in C++ (`ws_frame_header`), no external library.

## Server architecture

- **One client at a time.** The accept loop blocks in the inner send loop until
  the client closes.
- **V4L2 with 1 buffer.** Always dequeues the freshest frame; nothing queues
  behind it. Bigger buffer counts add tens of ms of latency.
- **Zero-copy video send.** `writev()` scatter-gathers the WebSocket header and
  the V4L2 mmap pointer in one syscall — JPEG bytes never enter userspace memory
  outside the kernel mmap.
- **Audio in a `std::jthread`.** Shares the client socket with the video loop
  via a `ClientWriter` that holds a mutex around `writev`. The mutex contends for
  <30ms/sec total — not a bottleneck.
- **ALSA auto-detection.** Scans cards for "USB", "Webcam", or "C270" in the
  card name. Override with `AUDIO_DEVICE=plughw:N,0`.
- **SCHED_FIFO** for the audio thread. Requires `CAP_SYS_NICE` or root, falls
  back gracefully and prints a warning. Run with `sudo` to actually get it.

## Browser compatibility footguns

- **Safari rejects MJPEG without DHT.** UVC webcams omit the standard Huffman
  tables to save bytes. Chrome substitutes defaults silently; Safari refuses to
  decode. The frontend prepends the JPEG-spec K.3 DHT segment to every frame.
- **AudioWorklet requires a secure context.** Safari does not expose
  `audioCtx.audioWorklet` over plain HTTP from non-localhost origins. Either
  serve over HTTPS (Tailscale serve is the easiest path), or access via SSH port
  forward to localhost.
- **Blob URLs over HTTPS are picky.** Reusing a single output buffer for the
  DHT-patched frame causes Safari to refuse the resulting Blob URL with "access
  control checks" — each frame must have its own `ArrayBuffer`. The buffer-reuse
  optimization is intentionally undone for that reason.
- **Video element starts muted** because of autoplay rules. We unmute on the
  first `pointerdown`. The same handler resumes the AudioContext.

## Drift correction

The Pi's audio sampling clock and the Mac's playback clock are not synced.
Without correction, the audio buffer either grows or drains over minutes. The
AudioWorklet runs a P-controller on buffer occupancy: target is 60ms of samples;
if higher, read slightly faster; if lower, slightly slower. Linear interpolation
between samples gives a fractional read position. Max rate adjustment is ±0.5%,
well below audible pitch shift.

## Pi target

- **Hostname:** `ananda@raspberrypi.local` (LAN) or Tailscale at `100.120.210.87`.
- **Camera:** Logitech C270 at `/dev/video0`. MJPEG up to 1280×960 @ 30fps.
- **Pi OS:** standard Raspberry Pi OS, 64-bit. `libasound2` is preinstalled.

## Things deliberately NOT done

- **Multi-client.** The current design serves one viewer at a time. Adding a
  broadcast loop is ~30 lines but unnecessary so far.
- **TLS in C++.** No OpenSSL, no self-signed certs. HTTPS is delegated to
  `tailscale serve` as a reverse proxy.
- **WebTransport / WebRTC.** Plain WebSocket is enough for ~30-50ms latency on
  LAN/Tailscale. Both alternatives add complexity without measurable wins for
  this use case.
- **Drift correction without rate adjustment.** Drop/duplicate samples and
  periodic resync were considered but produce audible artifacts.
- **Frontend in WASM/Rust.** The browser already runs native code for the only
  CPU-bound work (JPEG decode via `createImageBitmap`). WASM cannot beat it.
