# receiver_code

The display program (`receiver_app`): SDL2, KMS/DRM, two threads
(network + display). **Standalone** build, no Flutter/GTK dependency.

## Dependencies

```bash
sudo apt-get install -y build-essential cmake pkg-config libsdl2-dev
```

## Build

With CMake (recommended — also used to package releases):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/receiver_app --debug
```

Reproducible build, to deploy the binary on a different machine from the one
that compiles it (disables `-march=native`):

```bash
cmake -S . -B build -DPORTABLE=ON
```

Or as a one-liner, to iterate quickly during development:

```bash
g++ -o receiver_app receiver.cpp display_sdl.cpp -lSDL2 -O3 -march=native -pthread
```

## Running

```bash
sudo SDL_VIDEODRIVER=kmsdrm ./receiver_app --debug
```

Requires `root`, or `sudo setcap 'cap_sys_nice=eip' receiver_app` to get
real-time priority (`SCHED_FIFO`) without running as root.

Options: `--debug`, `--width <px> --height <px>` (forces a specific display
mode; without it, the receiver automatically follows the stream's resolution).

## Latency: flags and measurements

| Flag | Effect |
|---|---|
| *(default)* | KMS double buffering + late-latching (see below), except on a 5K panel (width ≥ 5000 px): late-latch is off there |
| `--no-latelatch` | disables late-latch pacing (back to "present as soon as ready") |
| `--latelatch` | turns late-latch on even on a 5K panel |
| `--triple-buffer` | back to SDL's default triple buffering (+1 frame of latency) |
| `--vstats` (or `RD_VSTATS=1`) | one `[VS]` line per second: source frames fresh/duplicate, displayed fresh/duplicate, vsyncs without a new image, dropped frames |

- **Double buffering**: `SDL_VIDEO_DOUBLE_BUFFER=1` — SDL waits for the vblank
  right after posting the flip, instead of leaving a third frame in the queue.
- **Late-latching**: the display thread sleeps until *(next vblank − budget)*,
  then takes the freshest frame, renders it and presents it just in time. The
  budget (render time + margin) adjusts itself; if `RenderPresent` does not block
  on the vblank, the mechanism disables itself (logged with `⚠️`). It is off by
  default on a 5K panel: on the 27" 5K iMac the panel (~59.98 Hz) and the Mac's virtual
  display (60.00 Hz) drift against each other with a ~55 s period, and with late-latch the
  frame arrival then keeps crossing the latch point, giving about 4.9 hitches per second
  (a repeated image plus a dropped one) instead of 0.56 without it, for about 7 ms more
  latency (23.4 → 30.8 ms receiver-side; two runs of 71 s with `--vstats`, one per setting).
  On the 21.5" 4K iMac (tiled output too, 4096x2304 at 59.9565 Hz) the same two runs showed
  no harm from late-latch: 0.40 hitches per second with a regular source, against 0.57 without
  it, and 7.7 ms less latency (19.7 against 27.4 ms), so it stays on there. One machine and
  one pair of runs each, with slightly different source regularity between the two runs.
- **`MSG_WAITFORONE`** on `recvmmsg`: without it, the end of a frame stayed
  stuck in the socket until the next frame arrived.

With `--debug`, one line per second breaks down where the time goes (in ms,
average and max in parentheses). The log labels are in French:

```
[LAT ms moy(max)] réseau 8.9(9.4) | boîte 3.1(7.9) | rendu 2.6(3.0) | vblank 2.1(2.4) | TOTAL 16.7(21.0) | budget 4.7
```

- **réseau** (network): first chunk received → frame complete (transmission + reassembly)
- **boîte** (mailbox): frame complete → picked up by the display thread
- **rendu** (render): texture upload + CPU rendering
- **vblank**: waiting for the flip (≈ the margin left by late-latching)
- **TOTAL**: first chunk received → flip done. This is the receiver-side latency,
  excluding capture and the panel's scan-out (~16 ms from top to bottom, unavoidable).

## Normal use

In practice this binary is not started by hand:
[`../receiver_helper`](../receiver_helper) (the headless `rd_helper` daemon)
supervises it — start, stop, sleep/wake, automatic restart.

## Display output

`receiver.cpp` does not talk to SDL: it drives a `DisplayOutput` (`display_output.h`). The contract
the late-latch pacing relies on: `render()` draws without waiting, `present()` blocks until the
vblank. Two implementations, chosen by `openDisplayOutput()`:

- `display_sdl.cpp`: the SDL2 code that used to live in `main()`, moved as is. Used for every
  panel that is not tiled (21.5" 4K iMacs on the stock kernel).
- `display_tiled_kms.cpp`: direct KMS for **tiled** panels (27" 5K iMacs, 21.5" 4K ones, with the
  patched `amdgpu`, see `../image/kernel-patches/`). One CRTC per tile fed by one framebuffer, one
  atomic commit per frame; NV12 converted by the GPU (GLES 3 on GBM/EGL, same Rec.709 matrix as
  SDL). In `auto` mode it is picked when the kernel exposes a tiled group, and the receiver falls
  back to SDL if it cannot start.

Options: `--output sdl|tiled|auto` (or `RD_OUTPUT`), `--pattern N` (test pattern for N seconds, no
network: colour bars, grey ramp and a bar crossing the tile seam; works with both outputs).

`--net-cpu N` / `--display-cpu N` (or `RD_NET_CPU` / `RD_DISPLAY_CPU`) choose the cores the
network and display threads are pinned to (defaults 2 and 3). On the 27" the Thunderbolt IRQ and the
network softirq all land on core 3, but moving the display thread to core 1 made no measurable
difference (4 runs of 60 s: 56.1-56.7 frames displayed per second either way).

`--blank` (tiled panels only) powers both tiles down and keeps the DRM master until SIGTERM; exit
code 2 if there is no tiled panel or the power-down fails. `rd_helper` uses it for sleep: after the
panel is turned off, the second tile re-announces itself (hotplug) and the kernel console then
re-enables the panel, unless a program holds the DRM master. Measured on the 27": panel stayed
off (`dpms=Off`) for 15 s, and the kernel's fbdev hotplug handler committed nothing.

Measured once on the 27" (iMac18,3, kernel 7.3.4 + patched `amdgpu`), 5120x2880 NV12 stream at
60 Hz from the Mac: 10.6 Gbit/s on the link, 0 lost packets, 54.8 frames displayed per second on
average (the dips follow the frames produced by the sender), `--debug` latency 24 ms on average
(network 9.8, mailbox 5.4, render 5.1, vblank wait 3.8). Mac conditions (power, Debug build) were
not controlled.
