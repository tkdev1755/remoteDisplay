#!/usr/bin/env bash
# Runs inside a debian:trixie container (see build-module.sh). Builds ONLY amdgpu.ko for the
# trixie-backports kernel 7.3.4+deb13-amd64, with the patches of linux-7.3/ applied, and stages it
# as /out/rootfs/usr/lib/modules/<release>/kernel/drivers/gpu/drm/amd/amdgpu/amdgpu.ko.xz (the
# path of the stock module, so it replaces it in the image).
#
# /work (a docker volume) caches the 167 MB source package, the extracted tree and the build.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive

REL=7.3.4+deb13-amd64          # kernel release of the module (what `uname -r` prints)
PKGVER=7.3.4-1~bpo13+1         # Debian package version, pinned in mkosi.profiles/5k-tiles
W=/work
JOBS=${JOBS:-8}                # the Docker VM has 8 GB: ~1 GB per job is plenty
mkdir -p $W /out

echo "== 1/6 apt: cross toolchain (arm64 host -> x86-64 module) and kernel source"
cat > /etc/apt/sources.list.d/backports.sources <<'EOF'
Types: deb
URIs: http://deb.debian.org/debian
Suites: trixie-backports
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.pgp
EOF
dpkg --add-architecture amd64
apt-get update -qq
apt-get install -y -qq --no-install-recommends \
    build-essential gcc-x86-64-linux-gnu binutils-x86-64-linux-gnu make bc bison flex \
    libssl-dev libelf-dev xz-utils patch rsync kmod python3 ca-certificates dwarves cpio file >/dev/null
apt-get install -y -qq --no-install-recommends -t trixie-backports "linux-source-7.3=$PKGVER" >/dev/null

echo "== 2/6 source tree, and the amd64 .config / Module.symvers of the exact stock kernel"
cd $W
[ -d linux-source-7.3 ] || tar -xf /usr/src/linux-source-7.3.tar.xz
if [ ! -d hdr ] || [ ! -d stock ]; then
    mkdir -p debs && cd debs
    apt-get download "linux-headers-$REL:amd64=$PKGVER" "linux-modules-$REL:amd64=$PKGVER" >/dev/null 2>&1
    cd $W; rm -rf hdr stock; mkdir hdr stock
    dpkg-deb -x debs/linux-headers-${REL}_*.deb hdr
    dpkg-deb --fsys-tarfile debs/linux-modules-${REL}_*.deb | tar -C stock -x --wildcards '*/amdgpu.ko.xz'
fi
H=$W/hdr/usr/src/linux-headers-$REL
test -f $H/.config && test -f $H/Module.symvers

echo "== 3/6 patches"
cd $W/linux-source-7.3
sum=$(cat /patches/*.diff | sha256sum | cut -c1-16)
if [ -f .rd-patched ]; then
    [ "$(cat .rd-patched)" = "$sum" ] || { echo "patches changed since the tree was patched: docker volume rm rd-kbuild-73"; exit 1; }
    echo "already applied ($sum)"
else
    for p in /patches/*.diff; do echo "-- $(basename $p)"; patch -p1 --no-backup-if-mismatch < "$p"; done
    echo "$sum" > .rd-patched
fi

echo "== 4/6 configure (stock .config; olddefconfig only drops the Rust options: no rustc here)"
cp $H/.config .config
cp $H/Module.symvers Module.symvers
MK="make ARCH=x86_64 CROSS_COMPILE=x86_64-linux-gnu- KERNELRELEASE=$REL -j$JOBS"
$MK olddefconfig >/dev/null
$MK modules_prepare >/dev/null

echo "== 5/6 build amdgpu.ko ($(date -u +%T))"
$MK M=drivers/gpu/drm/amd/amdgpu modules 2>&1 | grep -vE '^  (CC|LD|AR|HOSTCC|HOSTLD|AS|CHK|GEN|UPD|CALL|MKCAP|HDRTEST|OBJCOPY|STRIP|SYMLINK)' || true
ko=drivers/gpu/drm/amd/amdgpu/amdgpu.ko
test -f $ko
echo "built $(date -u +%T): $(stat -c %s $ko) bytes (with debug info)"

echo "== 6/6 check against the stock module, stage"
xz -dc $W/stock/usr/lib/modules/$REL/kernel/drivers/gpu/drm/amd/amdgpu/amdgpu.ko.xz > /tmp/amdgpu-stock.ko
x86_64-linux-gnu-strip --strip-debug -o /tmp/amdgpu-patched.ko $ko
for f in vermagic depends retpoline; do
    a=$(modinfo -F $f /tmp/amdgpu-stock.ko); b=$(modinfo -F $f /tmp/amdgpu-patched.ko)
    [ "$a" = "$b" ] && echo "$f identical: $a" | cut -c1-150 || { echo "!! $f differs: stock='$a' patched='$b'"; exit 1; }
done
for s in "Apple Inc." iMac; do
    n0=$(x86_64-linux-gnu-strings /tmp/amdgpu-stock.ko | grep -cx "$s" || true)
    n1=$(x86_64-linux-gnu-strings /tmp/amdgpu-patched.ko | grep -cx "$s" || true)
    echo "string '$s': stock=$n0 patched=$n1"
    [ "$n1" -gt "$n0" ] || { echo "!! the patch does not seem to be compiled in"; exit 1; }
done
dest=/out/rootfs/usr/lib/modules/$REL/kernel/drivers/gpu/drm/amd/amdgpu
rm -rf /out/rootfs; mkdir -p $dest
# crc32: what the kernel's xz decoder expects for modules.
xz -9e --check=crc32 -c /tmp/amdgpu-patched.ko > $dest/amdgpu.ko.xz
ls -l $dest/amdgpu.ko.xz
sha256sum $dest/amdgpu.ko.xz | tee /out/amdgpu.ko.xz.sha256
echo "== MODULE READY"
