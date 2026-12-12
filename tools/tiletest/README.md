# tiletest

Drives a DRM **tiled** display from one framebuffer and measures whether the tiles flip together.
Written to validate the patched `amdgpu` (see `image/kernel-patches/`) on a 27" 5K iMac before
writing a tile-aware output for `receiver_app`.

- Reads each connector's `TILE` property (kernel-parsed DisplayID topology), keeps the tiles of
  the first group, one CRTC per tile.
- One 5120x2880 XRGB8888 dumb buffer, double-buffered. Each tile's primary plane scans out the same
  buffer at its own offset (`SRC_X = h_loc * tile_w`).
- One atomic commit per frame flips every tile. A white bar (16 px/frame) crosses the seam: a tile
  one frame late would show as a visible step.
- Prints the page-flip event timestamps of both tiles (about 0 us apart when they flip on the same
  vblank, about 16.7 ms otherwise) and whether the vblank-count offset between the CRTCs changes.

Needs the DRM master, so stop the receiver first (`systemctl stop rd-helper`, then
`systemctl start rd-helper`). Build for the image (x86-64, links `libdrm.so.2`, already there):

```sh
docker run --rm --platform linux/amd64 -v "$PWD":/src:ro -v "$PWD":/out rd-image-builder:amd64 \
    sh -c 'gcc -O2 -Wall -Wextra -o /out/tiletest /src/tiletest.c $(pkg-config --cflags --libs libdrm)'
```

## Result, 27" iMac (iMac18,3), kernel 7.3.4 + patched amdgpu, 2026-12-12

2 tiles of 2560x2880 at 60 Hz (483.25 MHz each), 5120x2880 panel, 1800 frames:

```
59.98 fps, frames where one tile slipped by a vblank vs the other: 0 / 1800
timestamp skew between tiles: max 15 us, mean 0.2 us
frames not on the next vblank: 0 (0 vblanks missed)
```

The skew comes from the event timestamps, not from a camera. The picture was also checked by eye
(by the owner, no camera): the bar crosses the seam from one tile to the other with no tearing and
no step.
