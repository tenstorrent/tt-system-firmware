# Agent instructions for tt-system-firmware

## Before you push or open a PR

Run the CI-equivalent compliance check and make it pass:

```
scripts/check_sysfw_compliance.py            # checks commits in origin/main..HEAD (~10s)
scripts/check_sysfw_compliance.py --fix      # first auto-format changed C/C++ (clang-format) and Python (ruff)
```

- `/pr-ready` runs the same check and summarizes failures with suggested fixes.
- It checks **commits**, not the working tree. Commit first, then run it; if `--fix` changed files, fold the changes into the right commit (fixup/amend). Do not add "fix formatting" commits.
- CI runs this exact script (`.github/workflows/compliance.yml`), so a local pass means a CI pass. Details of failures are in `compliance.xml`.
- Never bypass with `--no-verify`. Never push or open a PR while it fails.
- Needs the Zephyr workspace checked out next to this repo (it finds `../zephyr` by path; `ZEPHYR_BASE` is set automatically) and the venv active so `ruff` and `clang-format` are on PATH (`clang-format` is only needed for `--fix`). Can be run from any directory.

## Commit rules (enforced by the checker)

- Sign off every commit: `git commit -s`.
- Zephyr style subject: `area: subarea: imperative summary` (e.g. `lib: bh_arc: add fan curve test`), no trailing period, wrapped body.
- Every new C/C++/asm/DTS/YAML source needs `Copyright (c) <year> Tenstorrent AI ULC` and `SPDX-License-Identifier: Apache-2.0` in the first lines.
- No merge commits; rebase on the target branch.
- Each commit must build.

## Common failures

| Check | Fix |
| --- | --- |
| ClangFormat / CheckpatchFile | `scripts/check_sysfw_compliance.py --fix`, then fix remaining checkpatch items by hand (the formatter does not fix them all) |
| Ruff | `ruff format <file>` and `ruff check --fix <file>` |
| Identity / Gitlint | Add `Signed-off-by` (`git commit -s --amend`), fix subject style |
| Kconfig | Every `CONFIG_*` referenced in code/docs must be defined in a Kconfig file |
| KeepSorted | Keep entries sorted between `# keep-sorted start` / `end` markers |
| Copyright | Add the TT header (see above) |

## Hooks

Run `scripts/add-git-hooks.sh` once per clone. It installs a pre-commit (fast format checks on staged files) and pre-push (runs `check_sysfw_compliance.py`) hook.
