# kernel-patches — amdgpu tiled-display support for Apple Retina iMacs

**Status: research, nothing here is wired into the image build yet.**

The panels of the 27" 5K iMacs (and the 21.5" 4K ones) are 2x1 tiled: two DisplayPort streams,
one per half. Apple's EFI only starts one of them, so Linux sees a single tile (3840x2160 on the
27" `iMac18,3`). A patch series by Richard Lane adds the vendor DPCD handshake to `amdgpu` so the
second tile is detected and DRM exposes the panel as a tiled monitor:

- v5 of the series: <https://lore.kernel.org/amd-gfx/ae2a2e6d-51f0-459c-8597-32fa8b4c96e2@gmail.com/>
- Alex Deucher answered "Acked and applied" to patch 2/3 on 2026-11-30, and Korben reported
  patches 1 and 3 as applied on 2026-11-27. Not in mainline yet (v7.4-rc6 has no
  `apple_imac_peer`). I did not check which tree or release will carry it.

The `iMac18,3` panel ids (`AE11` single / `AE12` tiled) are listed in the patch. The EDID read on
the 27" under the stock kernel has product code `0xAE11`, i.e. the "single tile" id.

## Does it apply?

Textual check only (`git apply --check` against the upstream tag, not Debian's patched tree).
Nothing was compiled and nothing was run on an iMac.

| Kernel | 1/3 GMC fb size | 2/3 unlock tile | 3/3 PowerPlay sync |
|---|---|---|---|
| 6.12.117 (Debian 13 today) | applies | 4 of 5 files fail (only `link_dp_capability.c` applies) | `dce100_resource.c` fails |
| 7.3.4 (trixie-backports) | applies | **fails as is**, `linux-7.3/0002` adapted | applies |
| 7.4-rc6 (mainline) | applies | applies | applies |

Patch 3/3 only concerns DCE <= 10 (older GPUs); the 27" has a Polaris GPU (DCE 11, from memory),
so it is not included here.

For 6.12 the failures are mechanical: `dm_suspend(void *handle)`, `apply_edid_quirks()` without a
`link` argument, no `prepare_ddc`/`wait_for_edid_ready` in `dm_helpers_read_local_edid()`, and the
end of `struct dc_link` differs. `DP_SOURCE_TABLE_REVISION` (0x310) exists in AMD's
`dpcd_defs.h` in 6.12 and in 7.3.

## Files

`linux-7.3/` holds patches 1/3 (unmodified) and 2/3 (context adapted, same added lines) in an
order that applies to a clean 7.3.4 tree:

```sh
git apply --check linux-7.3/0001-*.diff linux-7.3/0002-*.diff   # from the kernel source root
```

## Building a test image (branch 5k-tests)

```sh
image/kernel-patches/build-module.sh        # cross-compiles amdgpu.ko in Docker -> out/rootfs
PROFILE=dev EXTRA_PROFILES=bpo-kernel,5k-tiles NAME_SUFFIX=-5k image/scripts/build.sh
```

`build-module.sh` builds only `amdgpu.ko` from Debian's `linux-source-7.3` (7.3.4-1~bpo13+1) with
the patches of `linux-7.3/`, using the `.config` and `Module.symvers` of the stock
`7.3.4+deb13-amd64` kernel, then checks `vermagic`/`depends` against the stock module and stages
it as `amdgpu.ko.xz`. The `5k-tiles` mkosi profile copies it over the stock module and pins the
kernel to that exact version (`CONFIG_MODVERSIONS` is off: the kernel would not notice a mismatch).

Known differences with Debian's build: no Rust (`olddefconfig` drops 30 Rust/toolchain options)
and the module is not signed (`MODULE_SIG_FORCE` is off and lockdown needs Secure Boot, which
these iMacs do not have, so it loads and taints the kernel).

## First boot on the 27" (iMac18,3), 2026-12-12

Image `…-dev-5k`, kernel 7.3.4+deb13-amd64, patched `amdgpu.ko` (kernel tainted 12288 = out-of-tree
+ unsigned module, as expected). Read over SSH, nothing else touched:

- **The second tile is unlocked.** `DP-1` is `connected` (it was `disconnected` with the stock
  kernel). Both `eDP-1` and `DP-1` now expose EDID product code `0xAE12` (the "tiled" id of the
  patch table; the stock kernel read `0xAE11`), a DisplayID tiled-topology block with the same
  group id, and a native timing of 2560x2880 at 59.98 Hz (483.25 MHz).
- **The kernel console is already tiled.** `fb0` is 5120x2880, `crtc-0` and `crtc-1` are active in
  2560x2880, and their primary planes scan out the same framebuffer at x=0 and x=2560.
- `dmesg` shows `Link(1) training attempt 4 of 4 failed @ rate(20) x lane(4) … enabling link 1
  failed` twice (19:34:49 and 19:34:58), yet both CRTCs are active when read. Not understood.
- **`receiver_app` fails**: it picks `3840x2160` (a single-tile mode of `eDP-1`), then logs
  `Could not set videomode on CRTC` and thousands of `Could not queue pageflip: -28`. SDL's kmsdrm
  backend drives one connector; a tile-aware backend is needed (see below).
- **Both tiles really display.** A test pattern written to `/dev/fb0` (left half red, right half
  blue, white frame and a white band on the seam) showed up complete and aligned on the 27" panel
  (checked by eye). Unexplained: the console text seemed to wrap early on screen although
  `tty1` is 320x90.
- The Mac side already sends 5120x2880 when BetterDisplay's virtual screen is set to 2560x1440
  HiDPI (receiver log: `Flux 5120x2880 > dalle`).

## Open points

- Compilation and a boot test on the 27" are still to do.
- Even with a patched kernel, Linux will expose two 2560x2880 connectors, not one 5120x2880
  screen. `receiver_app` (SDL, kmsdrm, display 0 only) would need a KMS backend that drives both
  CRTCs from one 5120x2880 framebuffer.
- The kernel tries the ACPI-provided EDID before reading the panel; I did not check what the
  iMac's firmware returns there.
