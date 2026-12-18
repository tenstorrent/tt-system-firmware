---
name: pr-ready
description: Run the CI compliance checks locally (scripts/check_sysfw_compliance.py) and report PR readiness
context: fork
allowed-tools: Bash, Read, Glob, Grep
---

# PR Readiness Check

Run the same compliance check CI runs and report pass/fail. Do not modify
files, commit, or push.

## Steps

0. Work from the tt-system-firmware repo root, i.e. the directory that contains
   `scripts/check_sysfw_compliance.py`. If the current directory is not inside
   it (for example the session started in a parent directory and this repo was
   added as an extra working directory), `cd` there first and run every command
   below from it.

1. Confirm the work is committed. The checker only looks at commits in
   `origin/main..HEAD` (from the merge-base):
   ```bash
   git status --short
   git log --oneline origin/main..HEAD
   ```
   If there are uncommitted changes or no commits, say so: they are not checked.

2. Run the checker:
   ```bash
   ./scripts/check_sysfw_compliance.py
   ```
   Details are also written to `compliance.xml` and per-check `*.txt` files.

3. Report:
   - **PASS / FAIL** overall, with the failing check names (e.g. ClangFormat,
     CheckpatchFile, Ruff, Kconfig, Gitlint, Identity, copyright).
   - For each failure: `file:line` and the message, grouped by check.
   - A suggested fix per failure, using the "Common failures" table in
     `AGENTS.md`. Mention `./scripts/check_sysfw_compliance.py --fix` for
     formatting issues, and that fixes should be folded into the original
     commit (fixup/amend), not added as "fix formatting" commits.
   - Failures that look unrelated to the change (e.g. the branch is behind
     `origin/main`, or a failure in files the branch did not touch) flagged as
     likely pre-existing.
