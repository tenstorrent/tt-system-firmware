#!/bin/env bash

# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Tenstorrent AI ULC

# Print the given files, or stdin, without the tt-metal JIT build blocks: the
# "Building <target>, <op> step:" header, the command line after it, and the
# compiler diagnostics that follow. Each line is flushed, so the output of a
# test that is piped through this script shows up in the CI log at once.
#
# Usage: hide-build-logs.sh [<file>...]

awk '
	/^Building [^ ]+, (compile|link) step:$/ { skip = 2; next }
	skip == 2 { skip = 1; next }
	skip && /^(In file included from |[[:space:]]+from )/ { next }
	skip && /^\/[^ ]+:[0-9]+(:[0-9]+)?: / { next }
	skip && /^\/[^ ]+: In/ { next }
	skip && /^[[:space:]]*[0-9]* \|/ { next }
	{ skip = 0; print; fflush() }
' "$@"
