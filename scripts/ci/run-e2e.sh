#!/bin/env bash

# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2025 Tenstorrent AI ULC

# This script is run within CI to execute E2E flash tests.
# It assumes the following:
# - The Zephyr SDK is installed and available in the PATH
# - The Zephyr base directory is set in the ZEPHYR_BASE environment variable
# - All necessary dependencies to build the firmware are installed
# - The DUT is connected and enumerating over PCIe

set -e # Exit on error

# shellcheck source=scripts/ci/common.sh
source "$(dirname "$(realpath "$0")")/common.sh"

function print_help {
	echo -n "Usage: $0 [-p <pcie_index>] [-t test_set] [-k <keyfile>] "
	echo "<board_name> -- [additional twister args]"
	echo "Example: $0 -p 0 -t e2e-flash -k /tmp/test-key.pem p150a -- --clobber-output"
}

parse_args "k:p:t:h" "e2e-flash" "$@"

if [ -z "$KEYFILE" ]; then
    # Generate a temporary key file that will be deleted on exit
    echo "No signing key file provided, generating temporary key"
    KEYFILE=$(mktemp)
    echo "Generating key file at $KEYFILE"
    trap 'rm -f "$KEYFILE"' EXIT
    openssl genrsa -out "$KEYFILE" 2048
fi

print_config "end-to-end"
build_console

if [[ "$TEST_SET" == *"e2e-flash"* ]]; then
	# Run a full flash test, using tt-flash as the runner
	$ZEPHYR_BASE/scripts/twister -i -p $SMC_BOARD \
		--tag e2e-flash -T $TT_Z_P_ROOT/app \
		--west-flash="--force,--allow-major-downgrades" \
		--west-runner tt_flash \
		--device-testing -c \
		--device-flash-timeout 240 \
		--pytest-args=--flash-timeout=240 \
		--device-serial-pty "$TT_Z_P_ROOT/scripts/smc_console.py -d $CONSOLE_DEV -p" \
		--failure-script "$TT_Z_P_ROOT/scripts/smc_test_recovery.py --asic-id $ASIC_ID" \
		--flash-before \
		--outdir $ZEPHYR_BASE/twister-e2e-flash \
		--extra-args=SB_CONFIG_BOOT_SIGNATURE_KEY_FILE=\"$KEYFILE\" \
		-ll DEBUG \
		"${TWISTER_ARGS[@]}"
fi
