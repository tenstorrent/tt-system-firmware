#!/usr/bin/env bash
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
#
# Build the single-file orion-slt-dmc-recover binary with PyInstaller inside an
# Ubuntu 20.04 container so the binary runs on glibc >= 2.31 (Ubuntu 20.04+).
# Needs docker. No USB device is passed in, so the smoke tests never touch a board.
#
# Usage:  ./build.sh            # build into ./dist/orion-slt-dmc-recover
#         ./build.sh --no-test  # skip the smoke tests
#
# Run ./fetch-inputs.sh first to populate vendor/.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ -z "${IN_BUILD_CONTAINER:-}" ]; then
  IMAGE="orion-slt-dmc-recover-build:ubuntu2004"
  docker build -t "$IMAGE" - < "$HERE/Dockerfile.ubuntu2004"
  exec docker run --rm --user "$(id -u):$(id -g)" --hostname "$(hostname)" \
    -e IN_BUILD_CONTAINER=1 -v "$HERE:/src" "$IMAGE" ./build.sh "$@"
fi

cd "$HERE"

PYTHON="${PYTHON:-python3}"
VENV="${VENV:-$HERE/.venv}"
NAME="orion-slt-dmc-recover"
PYINSTALLER_VERSION="${PYINSTALLER_VERSION:-6.11.1}"

# --- sanity: the vendor tree must be complete -------------------------------
for f in vendor/tt-system-firmware/scripts/tooling/blackhole_recovery/recover-blackhole.py \
         vendor/tt-system-firmware/scripts/pyocd_utils.py \
         vendor/tt-system-firmware/scripts/pcie_utils.py \
         vendor/tt-system-firmware/scripts/tt_boot_fs.py \
         vendor/tt-system-firmware/scripts/encode_spirom_bins.py \
         vendor/tt-system-firmware/scripts/schemas/tt-boot-fs-schema.yml \
         vendor/tt-system-firmware/boards/tenstorrent/tt_blackhole/spirom_data_tables/ORION_SLT/read_only.txt; do
  [ -f "$f" ] || { echo "missing $f, run ./fetch-inputs.sh"; exit 1; }
done
ls vendor/bundle/*.tar.gz vendor/packs/*.pack >/dev/null

# --- isolated, pinned build environment -------------------------------------
if [ ! -x "$VENV/bin/python" ]; then
  "$PYTHON" -m venv "$VENV"
fi
"$VENV/bin/pip" install --quiet --upgrade pip wheel
"$VENV/bin/pip" install --quiet -r requirements.txt -c requirements.lock.txt "pyinstaller==$PYINSTALLER_VERSION"
"$VENV/bin/pip" freeze > requirements.lock.txt
"$VENV/bin/python" -c 'import pyocd, google.protobuf as p; from packaging.version import Version as V
assert V(pyocd.__version__) < V("0.43"), pyocd.__version__
assert V(p.__version__) >= V("5"), p.__version__
print("pyocd", pyocd.__version__, "protobuf", p.__version__)'

# --- record provenance into the bundle dir (shipped inside the binary) ------
{
  echo "built: $(date -u +%Y-%m-%dT%H:%M:%SZ) on $(hostname) ($(. /etc/os-release; echo $PRETTY_NAME), glibc $(ldd --version | head -1 | awk '{print $NF}'))"
  echo "python: $("$VENV/bin/python" --version)"
  echo "sha256:"; sha256sum vendor/bundle/*.tar.gz vendor/packs/*.pack
} > vendor/BUILD_INFO.txt

# --- PyInstaller -------------------------------------------------------------
rm -rf build dist
"$VENV/bin/pyinstaller" --log-level WARN --onefile --clean --name "$NAME" \
  --add-data "vendor:vendor" \
  --copy-metadata pyocd \
  --copy-metadata cmsis-pack-manager \
  --collect-all pyocd \
  --collect-data lark \
  --collect-all cmsis_pack_manager \
  --collect-all libusb_package \
  --collect-submodules imgtool \
  --collect-submodules pykwalify \
  --collect-submodules google.protobuf \
  --collect-data jsonschema \
  --hidden-import pyluwen \
  --hidden-import usb.core --hidden-import usb.backend.libusb1 \
  orion_slt_dmc_recover.py

ls -la "dist/$NAME"
sha256sum "dist/$NAME" | tee "dist/$NAME.sha256"

# --- smoke tests (no hardware needed; run as the build user) ---------------
if [ "${1:-}" != "--no-test" ]; then
  echo "== --version";     "dist/$NAME" --version
  echo "== --help";        "dist/$NAME" --help >/dev/null
  echo "== --list-probes"; "dist/$NAME" --list-probes || echo "(exit $?: expected 3 without a probe)"
  echo "== --dry-run";     "dist/$NAME" --dry-run --pcb-id 1234 --out-dir "build/smoke_dry_run"
  echo "smoke tests OK"
fi
