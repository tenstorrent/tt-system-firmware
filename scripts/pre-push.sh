#!/bin/bash

# Copyright (c) 2025 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

# Pre push hook to run compliance checks on a branch. Saves developers from
# waiting on CI to complete

set -e

# Read values git passes from stdin and discard them
while read local_ref local_oid remote_ref remote_oid; do
	:
done

echo "## Running compliance checks on commits. To skip these checks, run git push --no-verify ##"

manifest_base=$(git rev-parse --show-toplevel)
exec "$manifest_base/scripts/check_sysfw_compliance.py"
