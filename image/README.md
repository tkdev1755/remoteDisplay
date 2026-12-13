# image — the receiver system image

Reproducible build of the bootable USB image that turns an Intel iMac into a
remoteDisplay receiver. **Work in progress.**

**Status.** Tested on one machine, a 2017 21.5" 4K iMac (`iMac18,2`) over Thunderbolt 3:

- The `dev` profile boots from a USB stick in about 32 s (picker to picture) and streams at
  3840x2160 and at the panel's native 4096x2304 (59-60 fps, no packet loss, about 14-23 ms
  measured receiver-side).
- The `release` profile boots and streams on the same machine in about 30 s, with nothing to
  type (the build with the systemd first-boot wizard disabled included). Booting from the
  stick as the default boot device was checked too. This was done with the image published
  by CI as a GitHub Release (`v0.1.0-rc2`, the same commit as `v0.1.0`), downloaded and
  decompressed as described under "Using a release image", not only with a local build.
- Other models (2015-2019, 27") and the 5K path are untested. CI only checks that the
  image boots in QEMU (and the model-dependent panel parameter), not the GPU or Thunderbolt.

## What the image is

A GPT disk image with one FAT32 partition (`RDISPLAY`, EFI System type):

| File | Role |
|---|---|
| `EFI/BOOT/BOOTX64.EFI` | standalone GRUB, the fallback path Apple firmware boots |
| `vmlinuz`, `initrd.img` | Debian kernel + initramfs (with `live-boot`) |
| `live/filesystem.squashfs` | the whole system, zstd-compressed |

`toram` makes the initramfs copy the squashfs to RAM, so the drive is only read once
at boot (sequential, ~130 MB/s measured on the test drives) and a flaky drive cannot
take the system down afterwards. The root filesystem is read-only plus a RAM overlay;
logs are volatile and capped; core dumps are disabled.

Inside: Debian 13 (trixie), `systemd-networkd` (static `10.0.0.1/16`, MTU 65 520 on
`thunderbolt0`), a default-drop `nftables` policy (only the Mac, only UDP 5000/5002),
`rd_helper` and `receiver_app` in `/opt/remotedisplay`, and `rd-helper.service`
**without** the `network-online.target` dependency.

## Building

Needs Docker and the Dart SDK (rd_helper is cross-compiled on the host).

```bash
./scripts/build.sh                 # dev profile (SSH key + serial console)
PROFILE=release ./scripts/build.sh # what would be shipped
```

Output goes to `out/`: `.img`, `.img.zst`, `manifest.json` (version, sizes, SHA-256).
mkosi builds the root tree inside a Linux container (`builder/Containerfile`);
`scripts/pack.sh` assembles the disk image.

The `dev` profile adds `openssh-server` (key only, from `DEV_SSH_KEY` or
`~/.ssh/id_ed25519.pub`), a serial console, and a few diagnostic tools. Never ship it.

Reproducibility: the Debian packages come from the snapshot.debian.org snapshot named in
`SNAPSHOT` (one line, currently a date-time id), so a build next month installs the same
package versions. `SNAPSHOT=<id> ./scripts/build.sh` overrides it, `SNAPSHOT=none` uses
the latest packages. To update the pin: pick a recent id from
`https://snapshot.debian.org/archive/debian/?year=YYYY&month=M`, put it in `SNAPSHOT`,
rebuild, and re-test on the iMac. `SOURCE_DATE_EPOCH` defaults to the last commit time.

The build container is pinned too (base image digest, and its own packages from the same
snapshot plus a `debian-security` snapshot; see `builder/Containerfile`). The snapshots'
`Release` files expire after about a week, hence `Check-Valid-Until: no` (builder and mkosi):
the content is signed and pinned by id. One gap: mkosi 25.3 always adds the live
`security.debian.org`, so the image itself is not pinned against security updates published
after the snapshot.

Checked in CI (workflow `reproducibility`, started by hand, `scripts/repro-check.sh`): two
builds of the same commit from a clean cache give byte-identical release images. That holds
on one runner type; a build on another machine (e.g. an Apple Silicon Mac) is not guaranteed
to give the same checksum, so the reference checksum is the one built by CI.

## Releasing

Validate the release image on the iMac first (the release profile has no console, so QEMU
cannot boot-test it). Then:

```bash
git tag v0.1.0 && git push --tags
```

The `release` workflow builds the release profile from that commit, runs
`scripts/check-release.sh` (no dev-profile content, appliance config present, kernel
command line and panel parameter), and publishes a GitHub Release with the compressed image,
its manifest (`image_sha256` is the checksum of the decompressed image) and `SHA256SUMS`.
A tag with a `-` (for example `v0.1.0-rc1`) is marked as a pre-release.
`scripts/check-release.sh <image>` runs the same check locally.

## Using a release image

Download the `.img.zst`, the manifest and `SHA256SUMS` from the
[Releases](https://github.com/tkdev1755/remoteDisplay/releases) page, then on a Mac
(`zstd` comes from `brew install zstd`):

```bash
shasum -a 256 -c SHA256SUMS                     # both files must say OK
zstd -d remotedisplay-<version>-release.img.zst # keeps the .zst, writes the .img
shasum -a 256 remotedisplay-<version>-release.img
grep image_sha256 remotedisplay-<version>-release.manifest.json   # must match the line above
```

Then write the `.img` to a USB stick (`diskutil list external physical` to find it,
`diskutil unmountDisk /dev/diskN`, `sudo dd if=<image> of=/dev/rdiskN bs=4m`, eject).
Double-check the disk number: `dd` overwrites whatever it is pointed at. Hold Option at
power-on to pick the stick, or set it as the startup disk.

## Testing

```bash
docker run --rm -v "$PWD/..":/work rd-image-builder:native \
    /work/image/scripts/qemu-smoke.sh /work/image/out/remotedisplay-<version>-dev.img
```

`scripts/ci-smoke.sh <image>` runs that test once per simulated iMac model (SMBIOS
product name), to check that the 4096x2304 panel parameter is only added on the 21.5" 4K
models and `intel_idle.max_cstate=1` only on the 27" `iMac18,3`. It is what CI runs
(`.github/workflows/image.yml`: build the dev image on a native
amd64 runner, then the five boots, using KVM when available; the image is kept as a
7-day artifact for testing only). Hardware checks stay manual.

(or run `scripts/qemu-smoke.sh` directly if QEMU is installed locally.) It boots the
image as a USB drive in QEMU/OVMF, waits for the serial login prompt, then checks the
output of `rd-doctor`, which the dev image runs on the console after boot: root is a
RAM overlay, the squashfs was copied to RAM (`toram`), the journal is volatile, the
firewall is loaded, `rd-helper` is active, no failed units. `rd-doctor` is also in the
release image (`/usr/local/sbin/rd-doctor`) and will become the support tool.

This validates firmware → GRUB → kernel → live-boot → systemd, not the GPU or the
Thunderbolt link: those need the real hardware.

## Known issue: freezes on the 27" 5K iMac (iMac18,3)

Seen on one second-hand unit (i5-7500, microcode 0xf8) while streaming 5K at about
10.6 Gbit/s: the picture freezes, then the machine resets by itself and comes back on the
stick about a minute later. After the reboot, `dmesg` holds the record the CPU left behind:

```
mce: [Hardware Error]: CPU 3: Machine Check: 0 Bank 3: be00000000800400
mce: [Hardware Error]: TSC 0 ADDR ffffffff8d17200e MISC ffffffff8d17200e
mce: [Hardware Error]: PROCESSOR 0:906e9 TIME ... SOCKET 0 APIC 6 microcode f8
```

The status value was identical on every crash (four or more, on CPU 3 and on CPU 0). The
first two crashes happened before the first 7.3 image existed, so they ran a 6.12 kernel
(inferred from the build dates, not read from a log); the later ones ran 7.3.4. The newer
kernel and the patched `amdgpu` therefore do not look like the cause. The flags (UC and
PCC) mean the CPU context is corrupt, which is fatal.

What was measured (two runs, not replicated, so this is evidence and not a proof):

| CPU idle states allowed | Stream | Result |
|---|---|---|
| all (`POLL`, `C1`, `C1E`, `C3`, `C6`, `C7s`, `C8`) | 10.6 Gbit/s | froze after about 15 minutes |
| `POLL` and `C1` only | 10.6 Gbit/s | 2 h 40 min without a crash |

The 21.5" iMac, which carries a lighter stream (about 6–7 Gbit/s), never showed it. Whether
the cause is this particular unit, the load, or the C-state exits is not established.

**Workaround** (`intel_idle.max_cstate=1`): create `rd-extra.cfg` at the root of the
`RDISPLAY` partition of the stick. GRUB sources it before booting (see `scripts/pack.sh`):

```
set rd_extra="intel_idle.max_cstate=1"
```

Check after a boot with `cat /proc/cmdline`, and `ls /sys/devices/system/cpu/cpu0/cpuidle/`
must list only `state0` and `state1`. At equal load the cost was about +2 °C on the package
(72 °C against 70 °C on average); power draw was not measured.

To experiment without rebooting, write `1` (or `0` to restore) to
`/sys/devices/system/cpu/cpu*/cpuidle/state{2..6}/disable`; it is lost at the next boot.

The image now adds `intel_idle.max_cstate=1` itself when the SMBIOS product is `iMac18,3`
(`scripts/pack.sh`), so the file on the stick is no longer needed on that model. The
parameter comes before `rd-extra.cfg` on the kernel command line, so a different value set
there is applied after it. `rd-doctor` prints an `idle:` line with the parameter, and
`scripts/ci-smoke.sh` boots a simulated `iMac18,3` and checks it. Other models are
untouched: this unit is the only one seen failing.

## Known unknowns

- The QEMU smoke test cannot exercise the GPU (Mesa/LLVM stack), `thunderbolt0`, or
  the receiver itself — only the boot chain, RAM loading, firewall and services.
- Latency must be re-measured: the 20–30 ms figure was obtained on Pop!_OS with its
  own kernel and Mesa, Debian's versions differ.
- `receiver_app` is built `PORTABLE=ON` (no `-march=native`); the gain of a native
  build is still to be measured.
