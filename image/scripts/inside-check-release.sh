#!/usr/bin/env bash
# Runs in the builder container (see check-release.sh): opens a release image without booting it
# and checks that nothing from the dev profile leaked in and that the appliance config is there.
# The release profile has no serial console and no login, so QEMU cannot test it: this can.
set -uo pipefail

img="${IMG:?IMG must name the image file}"
cd /tmp
rm -rf rfs fs.sq BOOTX64.EFI
mcopy -i "$img@@1M" ::live/filesystem.squashfs fs.sq
mcopy -i "$img@@1M" ::EFI/BOOT/BOOTX64.EFI BOOTX64.EFI
unsquashfs -q -d rfs fs.sq etc usr/sbin usr/local/sbin usr/bin opt var/log root >/dev/null 2>&1 || true

bad=0
chk() { # chk <description> <command>
    if eval "$2" >/dev/null 2>&1; then echo "ok    $1"; else echo "FAIL  $1"; bad=$((bad + 1)); fi
}

echo "--- dev-only content must be absent"
chk "no sshd"                        "[ ! -e rfs/usr/sbin/sshd ]"
chk "no dev marker"                  "[ ! -e rfs/etc/remotedisplay-dev ]"
chk "no authorized_keys"             "[ ! -e rfs/root/.ssh/authorized_keys ]"
chk "serial getty not enabled"       "[ ! -e rfs/etc/systemd/system/getty.target.wants/serial-getty@ttyS0.service ]"
chk "rd-doctor-console not enabled"  "! ls rfs/etc/systemd/system/*/rd-doctor-console.service"
chk "no dev ssh firewall rule"       "[ ! -e rfs/etc/nftables.d/50-dev-ssh.nft ]"
chk "no fio"                         "[ ! -e rfs/usr/bin/fio ]"

echo "--- appliance config must be present"
chk "root locked"                    "grep -q '^root:\*:' rfs/etc/passwd"
chk "first-boot wizard masked"       "[ \"\$(readlink rfs/etc/systemd/system/systemd-firstboot.service)\" = /dev/null ]"
chk "journald volatile"              "grep -q Storage=volatile rfs/etc/systemd/journald.conf.d/10-volatile.conf"
chk "sysctl tuning"                  "[ -s rfs/etc/sysctl.d/90-remotedisplay.conf ]"
chk "module blacklist"               "grep -q brcmfmac rfs/etc/modprobe.d/10-remotedisplay.conf"
chk "coredump disabled"              "[ -s rfs/etc/systemd/coredump.conf.d/10-none.conf ]"
chk "nftables.d present"             "[ -e rfs/etc/nftables.d/00-placeholder.nft ]"
chk "firewall allows 5002"           "grep -q 5002 rfs/etc/nftables.conf"
chk "rd-helper enabled"              "[ -L rfs/etc/systemd/system/multi-user.target.wants/rd-helper.service ]"
chk "tty1 masked"                    "[ \"\$(readlink rfs/etc/systemd/system/getty@tty1.service)\" = /dev/null ]"
chk "rd-doctor present"              "[ -x rfs/usr/local/sbin/rd-doctor ]"
chk "receiver_app and rd_helper"     "[ -x rfs/opt/remotedisplay/receiver_app ] && [ -x rfs/opt/remotedisplay/rd_helper ]"
chk "pinned SDL shipped"             "ls rfs/opt/remotedisplay/lib/libSDL2-2.0.so.0*"
chk "no build logs left (reproducibility)" "[ ! -e rfs/var/log/alternatives.log ] && [ ! -e rfs/var/log/dpkg.log ]"

echo "--- bootloader"
chk "quiet kernel command line"      "strings -n 6 BOOTX64.EFI | grep -Eq 'live-media-path=/live +quiet loglevel=3'"
chk "no serial console arguments"    "! strings -n 6 BOOTX64.EFI | grep -E 'ttyS0|show_status'"
chk "panel parameter 4096x2304MR@60" "strings -n 6 BOOTX64.EFI | grep -q 'video=eDP-1:4096x2304MR@60'"
chk "idle limit for iMac18,3"        "strings -n 6 BOOTX64.EFI | grep -q 'intel_idle.max_cstate=1'"

if [ "$bad" -eq 0 ]; then echo "RELEASE CHECK: all checks passed"; else echo "RELEASE CHECK: $bad check(s) FAILED"; exit 1; fi
