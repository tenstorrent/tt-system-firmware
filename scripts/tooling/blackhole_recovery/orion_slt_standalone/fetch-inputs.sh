#!/usr/bin/env bash
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
#
# Populate vendor/ with everything the tool bundles, pinned to one release:
#   - the recovery scripts, taken from this repository at the release tag
#   - the release's recovery bundle, trimmed to the orion_slt entry
#   - the STM32G0 CMSIS pack
#   - optionally, the old firmware for --downgrade, from Confluence or a folder
# Needs git, curl, python3 and network access.
#
# Usage:  ./fetch-inputs.sh                       # no old firmware
#         ./fetch-inputs.sh --with-downgrade      # download it from Confluence
#         ./fetch-inputs.sh --downgrade-from DIR  # copy it from DIR
#
# --with-downgrade needs ATLASSIAN_EMAIL and ATLASSIAN_API_TOKEN, see README.md.
set -euo pipefail

FW_TAG=v19.17.3
FW_COMMIT=10543dc56799edfda1eeb16f9e832f3f5068c62c
FW_REPO=https://github.com/tenstorrent/tt-system-firmware
BUNDLE=fw-pack-$FW_TAG-recovery
BUNDLE_SHA256=236910693047958e2f6625dbf9754c9d5738c177af6ca6973d346dbcec6c657e
PACK=Keil.STM32G0xx_DFP.2.1.0.pack
PACK_SHA256=3076c0f9a6a9a99f7a2325a2e519bed0ac3a3c1db3553748ceeb5b0676645889

# Old firmware: DMC flash image (BMFW 0.3.1) from the Orion-SLT 2 Bring-Up page,
# and SPI image (ORION-1/image.bin) from syseng at tag slt_bh_v5.4
OLD_URL=https://tenstorrent.atlassian.net/wiki/rest/api/content/1703870606/child/attachment
OLD_DMC=bmfw_orion_slt1.bin
OLD_DMC_ID=att1699250876
OLD_DMC_SHA256=26e0581157724b2c8beb8d968b9033ce28fbff87752ed21f67f50579a469e4f3
SYSENG_REPO="${SYSENG_REPO:-git@yyz-gitlab.local.tenstorrent.com:tenstorrent/syseng.git}"
SYSENG_TAG=slt_bh_v5.4
OLD_SPI=image.bin
OLD_SPI_PATH=src/t6ifc/t6py/packages/tenstorrent/data/blackhole/spi-flash/ORION-1/image.bin
OLD_SPI_SHA256=0d7497fbed6423b857076c601fb7f8afff670f6d8590f698c4bf46a44193ae12

OLD_DIR=
DOWNLOAD_OLD=
if [ $# -eq 1 ] && [ "$1" = --with-downgrade ]; then
  DOWNLOAD_OLD=1
  if [ -z "${ATLASSIAN_EMAIL:-}" ] || [ -z "${ATLASSIAN_API_TOKEN:-}" ]; then
    echo "--with-downgrade needs ATLASSIAN_EMAIL and ATLASSIAN_API_TOKEN" >&2
    exit 2
  fi
elif [ $# -eq 2 ] && [ "$1" = --downgrade-from ]; then
  OLD_DIR="$(cd "$2" && pwd)"
  printf '%s  %s\n' "$OLD_DMC_SHA256" "$OLD_DIR/$OLD_DMC" \
    "$OLD_SPI_SHA256" "$OLD_DIR/$OLD_SPI" | sha256sum -c -
elif [ $# -ne 0 ]; then
  echo "usage: $0 [--with-downgrade | --downgrade-from DIR]" >&2
  exit 2
fi

cd "$(dirname "${BASH_SOURCE[0]}")"
REPO="$(git rev-parse --show-toplevel)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fetch() { # url sha256 output [curl options]
  curl -fsSL --retry 3 "${@:4}" -o "$3" "$1"
  echo "$2  $3" | sha256sum -c -
}

# Pass the token through a config file, so that it does not show up in ps.
fetch_old() { # attachment-id sha256 output
  fetch "$OLD_URL/$1/download" "$2" "$3" \
    -K <(printf 'user = "%s:%s"\n' "$ATLASSIAN_EMAIL" "$ATLASSIAN_API_TOKEN")
}

if [ -n "$DOWNLOAD_OLD" ]; then
  OLD_DIR="$TMP/old"
  mkdir "$OLD_DIR"
  fetch_old "$OLD_DMC_ID" "$OLD_DMC_SHA256" "$OLD_DIR/$OLD_DMC"
  GIT_LFS_SKIP_SMUDGE=1 git clone --depth 1 --branch "$SYSENG_TAG" \
    --no-checkout --filter=blob:none "$SYSENG_REPO" "$TMP/syseng"
  git -C "$TMP/syseng" show "$SYSENG_TAG:$OLD_SPI_PATH" |
    git -C "$TMP/syseng" lfs smudge > "$OLD_DIR/$OLD_SPI"
  echo "$OLD_SPI_SHA256  $OLD_DIR/$OLD_SPI" | sha256sum -c -
fi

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
if [ -n "$OLD_DIR" ]; then
  mkdir vendor/downgrade
  cp "$OLD_DIR/$OLD_DMC" vendor/downgrade/
  # syseng's ORION-1/image.bin is hex text (2 chars/byte), not raw binary;
  # decode it so vendor/downgrade/image.bin is the raw SPI image.
  python3 -c 'import sys; data=open(sys.argv[1],"rb").read().split(); open(sys.argv[2],"wb").write(bytes.fromhex(b"".join(data).decode()))' \
    "$OLD_DIR/$OLD_SPI" "vendor/downgrade/$OLD_SPI"
fi
echo "vendor/ is ready ($FW_TAG, $([ -n "$OLD_DIR" ] && echo with || echo without) old firmware)"
