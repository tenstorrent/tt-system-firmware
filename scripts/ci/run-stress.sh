#!/bin/env bash

# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2025 Tenstorrent AI ULC

# This script is run within CI to execute the stress tests.
# It assumes the following:
# - The Zephyr SDK is installed and available in the PATH
# - The Zephyr base directory is set in the ZEPHYR_BASE environment variable
# - All necessary dependencies to build the firmware are installed
# - The DUT is connected and enumerating over PCIe

set -e # Exit on error

# shellcheck source=scripts/ci/common.sh
source "$(dirname "$(realpath "$0")")/common.sh"

function print_help {
	echo -n "Usage: $(basename "$0") [-p <pcie_index>] [-t test_set] <board_name> -- "
    echo "[additional twister args]"
	echo "Example: $(basename "$0") -p 0 -t e2e-stress p150a -- --clobber-output"
}

parse_args "p:t:h" "e2e-stress" "$@"
print_config "stress"
build_console

if [[ "$TEST_SET" == *"e2e-stress"* ]]; then
	# Run the DMC tests
	echo "Running e2e stress tests..."
    # Reset the card first. If this fails tt-flash won't work either
    tt-smi -r
    # Run a full stress test, using tt-flash as the runner
    "$ZEPHYR_BASE/scripts/twister" -i -p "$SMC_BOARD" \
        --tag e2e-stress -T "$TT_Z_P_ROOT/app" \
        --west-flash="--force" \
        --west-runner tt_flash \
        --device-testing -c \
        --device-flash-timeout 120 \
        --pytest-args=--flash-timeout=120 \
        --pytest-args=--asic-id="$ASIC_ID" \
        --device-serial-pty "$TT_Z_P_ROOT/scripts/smc_console.py -p -d $CONSOLE_DEV" \
        --flash-before \
        --outdir "$ZEPHYR_BASE/twister-e2e-stress" \
		-ll DEBUG \
        "${TWISTER_ARGS[@]}"
fi
