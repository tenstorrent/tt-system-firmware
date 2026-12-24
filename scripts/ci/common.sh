# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Tenstorrent AI ULC

# Shared setup for the hardware test runners (run-smoke.sh, run-e2e.sh and
# run-stress.sh).
#
# Source this file to populate:
#   TT_Z_P_ROOT  - root of this repository
#   ZEPHYR_BASE  - Zephyr base from the environment, otherwise the one next to
#                  this repository
# then call the functions below in order. The caller must define print_help.

TT_Z_P_ROOT=$(realpath "$(dirname "$(realpath "${BASH_SOURCE[0]}")")"/../..)
ZEPHYR_BASE=${ZEPHYR_BASE:-$(realpath "$TT_Z_P_ROOT"/../zephyr)}

# Usage: parse_args <getopts string> <default test set> "$@"
#
# Parse [options] <board_name> [-- additional twister args], and populate:
#   BOARD, ASIC_ID, CONSOLE_DEV  - device under test, exported for use by scripts
#   SMC_BOARD, DMC_BOARD         - Zephyr board names for BOARD
#   TEST_SET                     - colon separated test sets to run
#   KEYFILE                      - signing key, if the runner accepts -k
#   TWISTER_ARGS                 - array of additional twister args
function parse_args {
	local optstring=$1
	local default_test_set=$2
	local opt
	shift 2

	if [ $# -lt 1 ]; then
		print_help
		exit 1
	fi

	ASIC_ID=0

	while getopts "$optstring" opt; do
		case "$opt" in
			k) KEYFILE=$OPTARG ;;
			p) ASIC_ID=$OPTARG ;;
			t) TEST_SET=$TEST_SET:$OPTARG ;;
			h) print_help; exit 0 ;;
			\?) print_help; exit 1 ;;
		esac
	done
	shift $((OPTIND-1))
	BOARD=$1
	# Remove board argument and --
	if [ $# -gt 1 ]; then
		shift 2
	else
		shift
	fi
	TWISTER_ARGS=("$@")

	CONSOLE_DEV="/dev/tenstorrent/$ASIC_ID"
	TEST_SET=${TEST_SET:-":$default_test_set"}

	export ASIC_ID
	export CONSOLE_DEV
	export BOARD

	SMC_BOARD=$("$TT_Z_P_ROOT"/scripts/rev2board.sh "$BOARD" smc)
	DMC_BOARD=$("$TT_Z_P_ROOT"/scripts/rev2board.sh "$BOARD" dmc)
}

# Usage: print_config <test name>
function print_config {
	echo "Using firmware root: $TT_Z_P_ROOT, Zephyr base: $ZEPHYR_BASE"
	echo "Running $1 tests on board: $BOARD, device: $CONSOLE_DEV, test set: ${TEST_SET}"
	if [ ${#TWISTER_ARGS[@]} -ne 0 ]; then
		echo "Additional twister args: ${TWISTER_ARGS[*]}"
	fi
}

# Build tt-fw-terminal, so we can access the device
function build_console {
	echo "Building tt-fw-terminal..."
	make -C "$TT_Z_P_ROOT"/scripts/tooling -j"$(nproc)"
}
