#!/usr/bin/env bash
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
#
# Populate vendor/ with everything the tool bundles, pinned to one release:
#   - the recovery scripts, taken from this repository at the release tag
#   - the release's recovery bundle, trimmed to the orion_slt entry
#   - the STM32G0 CMSIS pack
# Needs git, curl and network access.
set -euo pipefail

FW_TAG=v19.17.2
FW_COMMIT=633e8a91f9bb6d366325438cecd3a7a2012202a0
FW_REPO=https://github.com/tenstorrent/tt-system-firmware
BUNDLE=fw-pack-$FW_TAG-recovery
BUNDLE_SHA256=dd54c9ffb10bbdee4873dc32ad7a852c8dc99a106cd218469690bf2d27ccd238
PACK=Keil.STM32G0xx_DFP.2.1.0.pack
PACK_SHA256=3076c0f9a6a9a99f7a2325a2e519bed0ac3a3c1db3553748ceeb5b0676645889

cd "$(dirname "${BASH_SOURCE[0]}")"
REPO="$(git rev-parse --show-toplevel)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fetch() { # url sha256 output
  curl -fsSL --retry 3 -o "$3" "$1"
  echo "$2  $3" | sha256sum -c -
}

fetch "$FW_REPO/releases/download/$FW_TAG/$BUNDLE.tar.gz" "$BUNDLE_SHA256" "$TMP/$BUNDLE.tar.gz"
fetch "https://www.keil.com/pack/$PACK" "$PACK_SHA256" "$TMP/$PACK"
if ! git -C "$REPO" cat-file -e "$FW_COMMIT^{commit}" 2>/dev/null; then
  git -C "$REPO" fetch --no-tags "$FW_REPO" "refs/tags/$FW_TAG"
fi

rm -rf vendor
mkdir -p vendor/tt-system-firmware vendor/bundle vendor/packs

# Keep the repository layout: recover-blackhole.py finds its helpers and the
# spirom data tables relative to its own path.
git -C "$REPO" archive "$FW_COMMIT" -- \
  LICENSE \
  scripts/tooling/blackhole_recovery/recover-blackhole.py \
  scripts/pyocd_utils.py \
  scripts/pcie_utils.py \
  scripts/tt_boot_fs.py \
  scripts/encode_spirom_bins.py \
  scripts/board_metadata.yaml \
  scripts/schemas \
  boards/tenstorrent/tt_blackhole/spirom_data_tables/ORION_SLT |
  tar -x -C vendor/tt-system-firmware
printf '%s\n%s\n' "$FW_TAG" "$FW_COMMIT" > vendor/tt-system-firmware/VENDORED_FROM.txt

# Trim the bundle to orion_slt, metadata included, so that the tool cannot be
# pointed at another board.
mkdir -p "$TMP/full" "$TMP/slim/build"
tar -xzf "$TMP/$BUNDLE.tar.gz" -C "$TMP/full"
cp -r "$TMP/full/orion_slt" "$TMP/slim/"
rm -rf "$TMP/slim/orion_slt/python_proto_files/__pycache__"
cp "$TMP/full/"{pyocd_shared.py,pyocd_config_spi1.py,git_revision.txt} "$TMP/slim/"
cp "$TMP/full/build/spi1.flm" "$TMP/slim/build/"
awk '/^[^[:space:]#]/ { keep = /^orion_slt:/ } keep' \
  "$TMP/full/board_metadata.yaml" > "$TMP/slim/board_metadata.yaml"
grep -q '^orion_slt:' "$TMP/slim/board_metadata.yaml"
tar --sort=name --owner=0 --group=0 --mtime=2026-01-01 -czf \
  "vendor/bundle/$BUNDLE-orion_slt.tar.gz" -C "$TMP/slim" .

cp "$TMP/$PACK" vendor/packs/
echo "vendor/ is ready ($FW_TAG)"
