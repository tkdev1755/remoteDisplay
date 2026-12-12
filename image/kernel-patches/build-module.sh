#!/usr/bin/env bash
# Host entry point: builds the patched amdgpu.ko for the 7.3.4 trixie-backports kernel inside a
# Debian container and stages it in kernel-patches/out/rootfs (read by mkosi.profiles/5k-tiles).
#
# Needs Docker. Apple Silicon is fine: the module is cross-compiled (no x86 emulation), a few
# minutes on a warm cache. First run downloads ~170 MB of kernel source.
# To start from scratch: docker volume rm rd-kbuild-73
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
command -v docker >/dev/null || { echo "docker not found"; exit 1; }
docker info >/dev/null 2>&1 || { echo "Docker daemon is not running"; exit 1; }

mkdir -p "$here/out"
docker volume create rd-kbuild-73 >/dev/null

# Same pinned base image as image/builder/Containerfile.
docker run --rm \
    -v rd-kbuild-73:/work \
    -v "$here/linux-7.3":/patches:ro \
    -v "$here/out":/out \
    -v "$here/inside-container.sh":/inside-container.sh:ro \
    -e JOBS="${JOBS:-8}" \
    debian:trixie@sha256:4c25275446ca371766b8b093c696782eabce06263fccacb8d5d813b3dc44b308 \
    bash /inside-container.sh

echo "==> staged: $here/out/rootfs (profile 5k-tiles picks it up)"
