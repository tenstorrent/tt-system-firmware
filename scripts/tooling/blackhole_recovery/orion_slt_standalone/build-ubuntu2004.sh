#!/usr/bin/env bash
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
#
# Build orion-slt-dmc-recover inside an Ubuntu 20.04 container so the binary
# runs on glibc >= 2.31 (Ubuntu 20.04+). Needs docker; arguments go to build.sh.
# No USB device is passed in, so the smoke tests can never touch a board.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IMAGE="orion-slt-dmc-recover-build:ubuntu2004"
docker build -t "$IMAGE" - < "$HERE/Dockerfile.ubuntu2004"
docker run --rm --user "$(id -u):$(id -g)" --hostname "$(hostname)" \
  -v "$HERE:/src" "$IMAGE" ./build.sh "$@"
