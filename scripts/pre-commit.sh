#!/bin/bash

# Copyright (c) 2025 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

set -e

# Fast formatting checks on staged changes. The full CI-equivalent check is
# scripts/check_sysfw_compliance.py (run automatically on push).

echo "## Running formatting check on staged changes. To skip, run git commit --no-verify ##"

# Git worktrees set GIT_DIR to .git/worktrees/<name>. West then treats this
# checkout as a new workspace and fails importing zephyr/west.yml.
unset GIT_DIR GIT_WORK_TREE

if [ -z "${ZEPHYR_BASE}" ]; then
	zep_base=$(west list -f "{abspath}" zephyr)
	echo "ZEPHYR_BASE not set, using $zep_base"
else
	zep_base="${ZEPHYR_BASE}"
fi

git diff --cached | "${zep_base}/scripts/checkpatch.pl" -

staged=$(git diff --cached --name-only --diff-filter=AMR)
mapfile -t cfiles < <(grep -E '\.(c|h|cpp|hpp|cc|hh)$' <<<"$staged" || true)
mapfile -t pyfiles < <(grep -E '\.py$' <<<"$staged" || true)

if [ ${#cfiles[@]} -gt 0 ]; then
	clang-format --dry-run --Werror "${cfiles[@]}"
fi

if [ ${#pyfiles[@]} -gt 0 ]; then
	ruff format --diff "${pyfiles[@]}"
	ruff check --diff "${pyfiles[@]}"
fi
