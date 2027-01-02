#!/usr/bin/env python3
#
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

"""
TT System Firmware Compliance Checker

This script imports and runs the Zephyr compliance checker for tt-system-firmware.
It is the single entry point used by CI, the git hooks and developers/agents, so
a local pass means a CI pass.

    scripts/check_sysfw_compliance.py            # check commits in origin/main..HEAD
    scripts/check_sysfw_compliance.py --fix      # auto-format changed files first
    scripts/check_sysfw_compliance.py -c A..B    # explicit range (as upstream)

Checks run on *commits*, not the working tree: commit (with -s) before running.
Any other arguments are passed through to the upstream Zephyr checker.
"""

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

# Git worktrees set GIT_DIR, which makes west (used by the upstream checks) treat
# this checkout as a new workspace and fail importing zephyr/west.yml.
os.environ.pop("GIT_DIR", None)
os.environ.pop("GIT_WORK_TREE", None)

TT_SYS_FW_ROOT = Path(__file__).parent.absolute()
ZEPHYR_ROOT = TT_SYS_FW_ROOT.parents[1] / "zephyr"
zephyr_scripts_dir = ZEPHYR_ROOT / "scripts" / "ci"
os.environ.setdefault("ZEPHYR_BASE", str(ZEPHYR_ROOT))
# Upstream locates the git repo from the current directory.
os.chdir(TT_SYS_FW_ROOT.parent)

sys.path.insert(0, str(zephyr_scripts_dir))
import check_compliance  # noqa: E402

# Extend the upstream Kconfig allowlist with TT-specific symbols. Currently nothing.
_ZEPHYR_CI = Path(check_compliance.__file__).parent
check_compliance.KconfigCheck.UNDEF_KCONFIG_ALLOWLIST = (
    check_compliance.get_set_from_file(str(_ZEPHYR_CI / "undef_kconfig_allowlist.txt"))
)

# Extend the sysbuild Kconfig allowlist with TT-specific symbols. Currently nothing.
check_compliance.SysbuildKconfigCheck.UNDEF_KCONFIG_ALLOWLIST = (
    check_compliance.SysbuildKconfigCheck.UNDEF_KCONFIG_ALLOWLIST
)

# Upstream module_kconfigs greps only ZEPHYR_BASE/tests+samples+modules for
# symbol definitions, so tt-system-firmware's own Kconfig trees are invisible.
# Wrap the method to also grep GIT_TOP (set at runtime by check_compliance).
_orig_module_kconfigs = check_compliance.KconfigCheck.module_kconfigs


def _tt_module_kconfigs(self, regex):
    result = _orig_module_kconfigs(self, regex)
    tt_output = check_compliance.git(
        "grep",
        "-I",
        "-h",
        "--perl-regexp",
        regex,
        "--",
        ":tests",
        ":samples",
        ":modules",
        cwd=check_compliance.GIT_TOP,
        ignore_non_zero=True,
    )

    if tt_output:
        result += tt_output + "\n"
    return result


check_compliance.KconfigCheck.module_kconfigs = _tt_module_kconfigs


class CheckpatchFile(check_compliance.ComplianceTest):
    """
    Runs checkpatch on full files that were changed in the commit range
    """

    name = "CheckpatchFile"
    doc = "See https://docs.zephyrproject.org/latest/contribute/guidelines.html#coding-style for more details."

    def run(self):
        # Get changed C/C++ files
        try:
            files = check_compliance.git(
                "diff",
                "--name-only",
                "--diff-filter=AMR",
                check_compliance.COMMIT_RANGE,
            ).splitlines()
            c_files = [
                f
                for f in files
                if f.endswith((".c", ".h", ".cpp", ".hpp", ".cc", ".hh"))
                and (check_compliance.GIT_TOP / f).exists()
            ]
        except Exception as e:
            self.failure(f"Failed to get changed files: {e}")
            return

        if not c_files:
            return

        # Setup command
        cmd_base = [str(check_compliance.ZEPHYR_BASE / "scripts" / "checkpatch.pl")]

        # Check each file
        for fname in c_files:
            try:
                subprocess.run(
                    cmd_base + ["--no-tree", "-f", fname],
                    check=True,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    cwd=check_compliance.GIT_TOP,
                )
            except subprocess.CalledProcessError as ex:
                output = ex.output.decode("utf-8")
                regex = (
                    r"^\s*\S+:(\d+):\s*(ERROR|WARNING):(.+?):(.+)(?:\n|\r\n?)+"
                    r"^\s*#(\d+):\s*FILE:\s*(.+):(\d+):"
                )

                matches = re.findall(regex, output, re.MULTILINE)

                for m in matches:
                    self.fmtd_failure(
                        m[1].lower(), m[2], m[5], m[6], col=None, desc=m[3]
                    )

                # If the regex has not matched add the whole output as a failure
                if len(matches) == 0:
                    self.failure(output)


# Patch all ComplianceTest inheritors to convert warnings to errors
def err_fmtd(original, always_error):
    return lambda self, severity, *args, **kwargs: original(
        self,
        "error" if severity == "warning" or always_error else severity,
        *args,
        **kwargs,
    )


# List of compliance checks to exclude
exclude_checks = [
    "BinaryFiles",
    "KconfigBasicNoModules",
    "SysbuildKconfigBasic",
    "LicenseAndCopyrightCheck",
]
# items in this list will return the severity based on zephyr upstream
default_fmtd = ["Checkpatch", "CheckpatchFile"]
# items in this list will always return a severity of error
all_errors = ["ClangFormat"]

# all other items will convert warnings to errors only
for cls in check_compliance.inheritors(check_compliance.ComplianceTest):
    if cls.name not in default_fmtd:
        cls.fmtd_failure = err_fmtd(cls.fmtd_failure, cls.name in all_errors)


def _git(*args):
    return subprocess.run(
        ["git", *args],
        cwd=TT_SYS_FW_ROOT.parent,
        capture_output=True,
        text=True,
        check=False,
    )


def _default_base():
    ok = _git("rev-parse", "--verify", "-q", "origin/main").returncode == 0
    return "origin/main" if ok else "main"


def _merge_base(ref):
    """Fork point of HEAD and ref, so a branch behind ref isn't checked against
    changes it never made (CI rebases first; locally we may be behind)."""
    r = _git("merge-base", ref, "HEAD")
    return r.stdout.strip() if r.returncode == 0 and r.stdout.strip() else ref


def _fix_formatting(base):
    """Auto-format C/C++ and Python files changed in base..HEAD."""
    changed = _git("diff", "--name-only", "--diff-filter=AMR", f"{base}..").stdout
    files = changed.splitlines()
    cfiles = [
        f for f in files if f.endswith((".c", ".h", ".cpp", ".hpp", ".cc", ".hh"))
    ]
    pyfiles = [f for f in files if f.endswith(".py")]
    top = _git("rev-parse", "--show-toplevel").stdout.strip()
    if cfiles:
        subprocess.run(["clang-format", "-i", *cfiles], cwd=top, check=False)
    if pyfiles:
        subprocess.run(["ruff", "format", *pyfiles], cwd=top, check=False)
        subprocess.run(["ruff", "check", "--fix", *pyfiles], cwd=top, check=False)
    print("## Formatting applied; amend/fixup your commit(s) before pushing ##")


def run():
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument(
        "--base", help="compare against this ref (default: origin/main)"
    )
    parser.add_argument(
        "--fix", action="store_true", help="auto-format changed files first"
    )
    parser.add_argument(
        "--skip-copyright", action="store_true", help="do not run check-copyright.py"
    )
    parser.add_argument("-h", "--help", action="store_true")
    own, rest = parser.parse_known_args()
    # Tolerate a bare "--" separator; the upstream parser would reject it.
    rest = [a for a in rest if a != "--"]

    if own.help:
        print(__doc__)
        print(
            "Options: --base REF, --fix, --skip-copyright. Upstream options follow:\n"
        )
        rest.append("--help")

    explicit_range = any(
        a in ("-c", "--commits", "--all-commits") or a.startswith("--commits=")
        for a in rest
    )
    base = _merge_base(own.base or _default_base())
    if not explicit_range:
        rest = ["-c", f"{base}..", *rest]

    if own.fix:
        _fix_formatting(base)

    if (
        not own.help
        and _git("status", "--porcelain", "--untracked-files=no").stdout.strip()
    ):
        print(
            "WARNING: uncommitted changes present; only commits in the range are checked.",
            file=sys.stderr,
        )

    for exclude in exclude_checks:
        rest.extend(["-e", exclude])

    rc = 0
    try:
        check_compliance.main(rest)
    except SystemExit as e:
        rc = e.code if isinstance(e.code, int) else 1

    if not own.skip_copyright and not own.help:
        cp = subprocess.run(
            [sys.executable, str(TT_SYS_FW_ROOT / "check-copyright.py")],
            cwd=TT_SYS_FW_ROOT.parent,
            check=False,
        )
        rc = rc or cp.returncode

    if not own.help:
        print(
            "## Compliance checks PASSED ##"
            if rc == 0
            else "## Compliance checks FAILED (details in compliance.xml) ##"
        )
    sys.exit(rc)


if __name__ == "__main__":
    run()
