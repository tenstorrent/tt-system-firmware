#!/bin/env bash

# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2025 Tenstorrent AI ULC

# This script is run within CI to execute the smoke tests.
# It assumes the following:
# - The Zephyr SDK is installed and available in the PATH
# - The Zephyr base directory is set in the ZEPHYR_BASE environment variable
# - All necessary dependencies to build the firmware are installed
# - The DUT is connected and enumerating over PCIe
# - An ST-Link adapter is connected to the DUT to flash firmware

set -e # Exit on error

# shellcheck source=scripts/ci/common.sh
source "$(dirname "$(realpath "$0")")/common.sh"

function print_help {
	echo -n "Usage: $(basename "$0") [-p <pcie_index>] [-t test_set] <board_name> -- "
	echo "[additional twister args]"
	echo "Example: $(basename "$0") -p 0 -t dmc -t smc p150a -- --clobber-output"
}

parse_args "p:t:h" "dmc:smc" "$@"
print_config "smoke"
build_console

# Make sure we have STM32 target support
pyocd pack install stm32g0b1ceux stm32u375veix

# Build the tt-bootstrap flash loading algorithms
echo "Building tt-bootstrap flash loading algorithms..."
"$TT_Z_P_ROOT"/scripts/tooling/blackhole_recovery/data/bh_flm/build-flm.sh
"$TT_Z_P_ROOT"/scripts/tooling/blackhole_recovery/data/bh_flm_u3/build-flm.sh

if [[ "$TEST_SET" == *"dmc"* ]]; then
	# Run the DMC tests
	echo "Running DMC tests..."
	# Run tests tagged with "smoke"
	"$ZEPHYR_BASE"/scripts/twister -i \
		-p "$DMC_BOARD" --device-testing \
		--west-flash \
		--device-serial-pty "$TT_Z_P_ROOT/scripts/dmc_rtt.py" \
		--flash-before \
		--device-flash-timeout 240 \
		--overflow-as-errors \
		--tag smoke \
		--alt-config-root "$TT_Z_P_ROOT/test-conf/samples" \
		--alt-config-root "$TT_Z_P_ROOT/test-conf/tests" \
		-T "$ZEPHYR_BASE/samples" -T "$ZEPHYR_BASE/tests" -T "$TT_Z_P_ROOT/tests" \
		-T "$TT_Z_P_ROOT/samples" \
		--outdir "$ZEPHYR_BASE/twister-dmc-smoke" \
		"${TWISTER_ARGS[@]}"
fi

if [[ "$TEST_SET" == *"smc"* ]]; then
	# Run the SMC tests
	echo "Running SMC tests..."
	# Flash the DMFW app back onto the DMC. Otherwise the flash device
	# will not be muxed to the SMC, and flash tests will fail
	"$ZEPHYR_BASE/scripts/twister" -i \
		--tag e2e \
		-p "$DMC_BOARD" --device-testing \
		--device-serial-pty "$TT_Z_P_ROOT/scripts/dmc_rtt.py" \
		--west-flash \
		--flash-before \
		--device-flash-timeout 240 \
		--overflow-as-errors \
		-T "$TT_Z_P_ROOT/app" \
		--outdir "$ZEPHYR_BASE/twister-dmc-e2e" \
		"${TWISTER_ARGS[@]}"

	  # Run tests tagged with "smoke"
	"$ZEPHYR_BASE/scripts/twister" -i \
		-p "$SMC_BOARD" --device-testing \
		--device-serial-pty "$TT_Z_P_ROOT/scripts/smc_console.py -d $CONSOLE_DEV" \
		--failure-script "$TT_Z_P_ROOT/scripts/smc_test_recovery.py" \
		--flash-before \
		--west-flash="--no-prompt,--asic-id=$ASIC_ID" \
		--west-runner tt_bootstrap \
		--device-flash-timeout 120 \
		--overflow-as-errors \
		--tag smoke \
		--alt-config-root "$TT_Z_P_ROOT/test-conf/samples" \
		--alt-config-root "$TT_Z_P_ROOT/test-conf/tests" \
		-T "$ZEPHYR_BASE/samples" -T "$ZEPHYR_BASE/tests" \
		-T "$TT_Z_P_ROOT/tests" -T "$TT_Z_P_ROOT/samples" \
		--outdir "$ZEPHYR_BASE/twister-smc-smoke" \
		"${TWISTER_ARGS[@]}"
fi
