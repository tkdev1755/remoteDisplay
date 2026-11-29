#!/usr/bin/env bash
# Static check of a release image (no boot): no dev-profile content, appliance config present.
#
#   ./scripts/check-release.sh out/remotedisplay-<version>-release.img
#
# Needs Docker and the rd-image-builder:native image (built by scripts/build.sh).
set -euo pipefail

img="${1:?usage: check-release.sh <release image>}"
repo="$(cd "$(dirname "$0")/../.." && pwd)"
img_abs="$(cd "$(dirname "$img")" && pwd)/$(basename "$img")"
case "$img_abs" in "$repo"/*) ;; *) echo "the image must live inside the repository ($repo)"; exit 1;; esac

docker run --rm -v "$repo":/work -e IMG="/work/${img_abs#"$repo"/}" \
    rd-image-builder:native /work/image/scripts/inside-check-release.sh
