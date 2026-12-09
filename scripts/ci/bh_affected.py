#!/usr/bin/env python3
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
"""Decide whether a change can affect Blackhole (BH) hardware tests.

  1. `--configure`: run a CMake-only sysbuild for each BH board the hardware jobs
     test, plus a CMake-only Twister run for the tests they run, at the PR's
     merge base. Kconfig and devicetree are resolved as in a real BH build, but
     nothing is compiled.
  2. (default) intersect the PR's changed files with that graph: compiled
     sources, headers reachable by #include, build inputs (Kconfig, CMake,
     devicetree), and the directories of the selected tests.
  3. `--quick`: decide from file names alone (docs-only, or an always-run path)
     before any of that is set up.

A Grendel-only driver is selected by Kconfig/devicetree, so its sources never
appear in a BH build graph and the PR is reported as not affecting BH. Anything
that does appear in the graph, including config files, runs BH.

Fails safe: anything not provably irrelevant is reported as affecting BH.
"""

import argparse
import concurrent.futures
import fnmatch
import json
import os
import re
import shlex
import subprocess
import sys
import time
from pathlib import Path

# Used only if .github/ci_boards.json cannot be read.
FALLBACK_BOARDS = ["p100a", "p150a", "p300a"]

# Changes that can never affect a BH hardware run.
IGNORE = [
    "doc/*",
    "docs/*",
    "*.md",
    "*.rst",
    "*.dox",
]

# Files that influence a BH run without appearing in the build graph
# (test harness, tooling that wraps the build, CI definition, manifest).
ALWAYS = [
    "west.yml",
    "module.yml",  # Zephyr module manifests, including nested ones
    "*/module.yml",
    "VERSION",
    "cmake/*",
    "scripts/*",
    "zephyr/blobs/*",
    "*/pytest/*",
    "pytest.ini",
    "conftest.py",
    ".github/workflows/hardware-smoke.yml",
    ".github/workflows/bh-graph-cache.yml",
    ".github/workflows/build-fw.yml",
    ".github/workflows/prepare-*",
    ".github/ci_boards.json",
    ".github/boards.json",
    # Board and SoC definitions, including metadata that Zephyr and Twister read
    # outside the generated build graph (revisions, supported features, targets).
    # These directories are BH-only, and Zephyr loads files there by wildcard
    # (e.g. Kconfig.defconfig.tt_blackhole*), so a newly added file is not in the
    # base graph: any change under them counts.
    "boards/tenstorrent/tt_blackhole/*",
    "soc/tenstorrent/tt_blackhole/*",
]

HEADER_SUFFIXES = {".h", ".hpp", ".inc", ".def"}


def match_any(path, patterns):
    base = os.path.basename(path)
    return any(fnmatch.fnmatch(path, p) or fnmatch.fnmatch(base, p) for p in patterns)


def smoke_boards(repo):
    """BH boards the hardware smoke jobs run on: ci_boards.json "supports_smoke"."""
    try:
        data = json.loads((repo / ".github/ci_boards.json").read_text(encoding="utf-8"))
        boards = [b["board"] for b in data["bh"] if b.get("supports_smoke") is True]
    except (OSError, ValueError, KeyError):
        boards = []
    return boards or FALLBACK_BOARDS


def zephyr_base(repo):
    return os.environ.get("ZEPHYR_BASE") or str(repo.parent / "zephyr")


def rev2board(repo, board, cluster="smc"):
    return subprocess.check_output(
        [str(repo / "scripts/rev2board.sh"), board, cluster], text=True
    ).strip()


def board_commands(repo, out, board, jobs, zbase):
    alt = [
        "--alt-config-root",
        str(repo / "test-conf/samples"),
        "--alt-config-root",
        str(repo / "test-conf/tests"),
    ]
    cmds = [
        # The firmware bundle (what build-fw.yml and the e2e tests flash).
        [
            "west",
            "build",
            "-d",
            str(out / board),
            "--sysbuild",
            "--cmake-only",
            "-p",
            "-b",
            rev2board(repo, board, "smc"),
            str(repo / "app/smc"),
        ],
    ]
    # The tests scripts/ci/run-smoke.sh runs on hardware: twister selects
    # them (tags, platform filters, test-conf overrides) and, with
    # --cmake-only, configures each one without compiling.
    # run-smoke.sh also passes Zephyr's own tests and samples, which
    # test-conf can tag for BH.
    smoke_roots = [
        str(repo / "tests"),
        str(repo / "samples"),
        f"{zbase}/tests",
        f"{zbase}/samples",
    ]
    for cluster, tag, roots in (
        ("smc", "smoke", smoke_roots),
        ("dmc", "smoke", smoke_roots),
        # run-smoke.sh also runs the DMC e2e suite over app/, and
        # run-e2e.sh runs --tag e2e-flash -T app on the SMC board.
        ("dmc", "e2e", [str(repo / "app")]),
        ("smc", "e2e-flash", [str(repo / "app")]),
    ):
        tw = [
            "west",
            "twister",
            "-p",
            rev2board(repo, board, cluster),
            "--tag",
            tag,
            "--cmake-only",
            # Select as the hardware runs do. Twister drops every device test
            # unless a serial device is named, so give it a dummy one.
            "--device-testing",
            "--device-serial-pty",
            "/bin/true",
            "-j",
            str(jobs),
            "--outdir",
            str(out / f"{board}-twister-{cluster}-{tag}"),
        ] + alt
        for r in roots:
            tw += ["-T", r]
        cmds.append(tw)
    return cmds


def configure_board(repo, out, board, jobs, zbase):
    """Configure one board; returns (board, seconds, ok, suites). Output goes to <out>/<board>.log."""
    start = time.monotonic()
    ok = True
    suites = {}  # twister run -> number of suites selected
    with open(out / f"{board}.log", "w", encoding="utf-8") as log:
        for cmd in board_commands(repo, out, board, jobs, zbase):
            log.write("+ " + " ".join(cmd) + "\n")
            log.flush()
            rc = subprocess.call(cmd, cwd=repo, stdout=log, stderr=subprocess.STDOUT)
            if cmd[1] == "twister":
                outdir = Path(cmd[cmd.index("--outdir") + 1])
                try:
                    suites[outdir.name.split("-twister-")[1]] = suite_count(
                        outdir / "twister.json"
                    )
                except (OSError, ValueError):
                    pass
            if rc and cmd[1] == "build":
                ok = False
                break
            if rc:
                # twister exits 1 for selection errors (nothing was written) but
                # also when individual test configurations fail to configure.
                # The first leaves the test list incomplete, so it is fatal. The
                # second does not: those tests are still in twister.json, so
                # their directories are tracked, and they would fail the same
                # way on hardware. Selecting no tests at all exits 0.
                outdir = Path(cmd[cmd.index("--outdir") + 1])
                if not (outdir / "twister.json").is_file():
                    ok = False
                    break
                log.write(
                    f"WARNING: twister exited {rc}; some test configurations failed\n"
                )
    return board, time.monotonic() - start, ok, suites


def configure_boards(repo, out, boards):
    """Configure the given boards concurrently; returns True if all succeeded."""
    out.mkdir(parents=True, exist_ok=True)
    zbase = zephyr_base(repo)
    # Boards are independent, so configure them concurrently. Split the CPUs
    # between the twister runs so they do not oversubscribe the machine.
    jobs = max(2, (os.cpu_count() or 4) // len(boards))
    start = time.monotonic()
    failed = False
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(boards)) as ex:
        futs = [ex.submit(configure_board, repo, out, b, jobs, zbase) for b in boards]
        for f in concurrent.futures.as_completed(futs):
            board, secs, ok, suites = f.result()
            print(
                f"configured {board}: {'ok' if ok else 'FAILED'} in {secs:.0f}s; "
                f"suites selected: {suites}",
                file=sys.stderr,
            )
            if not ok:
                failed = True
                tail = (
                    (out / f"{board}.log")
                    .read_text(errors="replace")
                    .splitlines()[-40:]
                )
                print("\n".join(tail), file=sys.stderr)
    print(f"configure total: {time.monotonic() - start:.0f}s", file=sys.stderr)
    if failed:
        return False
    write_manifest(repo, out, zbase)
    return True


def ninja_unescape(s):
    return s.replace("$ ", " ").replace("$:", ":").replace("$$", "$")


def collect_inputs(repo, build_root):
    """Return (files, sources, include_dirs), all as repo-relative strings."""
    repo = repo.resolve()
    prefix = str(repo) + "/"
    # Paths may be spelled through a symlink; match the literal and real prefix.
    pat = re.compile(
        r"(?:%s)/[^\s:|\"'$;]+"
        % "|".join({re.escape(str(repo)), re.escape(os.path.abspath(repo))})
    )
    files, sources, inc_dirs = set(), set(), set()

    def rel(p):
        p = os.path.normpath(p)
        rp = os.path.realpath(p)
        for cand in (p, rp):
            if cand.startswith(prefix):
                return cand[len(prefix) :]
        return None

    for ninja in Path(build_root).rglob("build.ninja"):
        text = ninja_unescape(ninja.read_text(errors="replace"))
        for m in pat.finditer(text):
            r = rel(m.group(0))
            # Keep paths that no longer exist (a deleted file), but not directories.
            if r and not os.path.isdir(repo / r):
                files.add(r)

    for cc in Path(build_root).rglob("compile_commands.json"):
        for entry in json.loads(cc.read_text()):
            r = rel(entry["file"])
            if r:
                files.add(r)
                sources.add(r)
            toks = (
                shlex.split(entry.get("command", ""))
                if "command" in entry
                else entry.get("arguments", [])
            )
            it = iter(toks)
            for t in it:
                d = None
                if t in ("-I", "-isystem", "-iquote"):
                    d = next(it, None)
                elif t.startswith("-I"):
                    d = t[2:]
                elif t.startswith("-isystem"):
                    d = t[8:]
                if d:
                    r = rel(
                        d if os.path.isabs(d) else os.path.join(entry["directory"], d)
                    )
                    if r is not None:
                        inc_dirs.add(r)
    return files, sources, inc_dirs


def collect_test_dirs(repo, build_root, zephyr_base):
    """Directories of every test twister selected, plus their test-conf overrides.

    Anything under these (testcase.yaml, sources, overlays, test-conf alt config)
    can change what runs on the BH hardware.
    """
    repo = repo.resolve()
    dirs = set()
    for tj in Path(build_root).rglob("twister.json"):
        for ts in json.loads(tj.read_text()).get("testsuites", []):
            abs_dir = os.path.normpath(os.path.join(zephyr_base, ts["path"]))
            if abs_dir.startswith(str(repo) + "/"):
                dirs.add(abs_dir[len(str(repo)) + 1 :])
            # test-conf mirrors the layout of the tests/ or samples/ root.
            m = re.search(r"/(tests|samples)/(.*)$", abs_dir)
            if m:
                dirs.add(f"test-conf/{m.group(1)}/{m.group(2)}")
    return dirs


MANIFEST = "inputs.json"


def write_manifest(repo, out, zbase):
    """Record the input sets now, while the configured checkout is in place.

    The base graph is configured before the PR head is checked out, so files
    the PR deletes would no longer exist when `analyze` runs. Reading them from
    here keeps deleted files (and the headers they include) visible.
    """
    files, sources, inc_dirs = collect_inputs(repo, out)
    data = {
        "files": sorted(files),
        "sources": sorted(sources),
        "inc_dirs": sorted(inc_dirs),
        "headers": sorted(header_closure(repo, sources, inc_dirs)),
        "test_dirs": sorted(collect_test_dirs(repo, out, zbase)),
    }
    (out / MANIFEST).write_text(json.dumps(data, indent=1), encoding="utf-8")


def load_inputs(build_root):
    """Return (files, headers, test_dirs) from the manifest `configure` wrote."""
    d = json.loads((Path(build_root) / MANIFEST).read_text(encoding="utf-8"))
    return set(d["files"]), set(d["headers"]), set(d["test_dirs"])


INCLUDE_RE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]', re.M)


def header_closure(repo, sources, inc_dirs):
    """Repo headers transitively #included by the compiled sources.

    A poor man's depfile: no preprocessing, so #ifdef'd includes are followed
    too (over-approximation, which is the safe direction).
    """
    seen, todo = set(), list(sources)
    done = set()
    while todo:
        cur = todo.pop()
        if cur in done:
            continue
        done.add(cur)
        try:
            text = (repo / cur).read_text(errors="replace")
        except OSError:
            continue
        for kind, name in INCLUDE_RE.findall(text):
            cands = ([os.path.dirname(cur)] if kind == '"' else []) + sorted(inc_dirs)
            for d in cands:
                r = os.path.normpath(os.path.join(d, name))
                if (repo / r).is_file():
                    # Follow every match, not just the first: the per-command
                    # include order is not tracked, and a header that shadows
                    # another may be the one the compiler picked.
                    seen.add(r)
                    todo.append(r)
    return seen


def selects_tests(path):
    """Files that decide which tests Twister selects."""
    if os.path.basename(path) in ("testcase.yaml", "sample.yaml"):
        return True
    return path.startswith("test-conf/") and path.endswith((".yaml", ".yml"))


SOURCE_EXT = (".c", ".S", ".cpp", ".cc")


def glob_source_dirs(repo, files):
    """Directories whose CMakeLists.txt collects sources with file(GLOB ...):
    a new source file there is compiled without any CMake change."""
    dirs = set()
    for f in files:
        if os.path.basename(f) == "CMakeLists.txt":
            try:
                text = (repo / f).read_text(errors="replace")
            except OSError:
                continue
            if re.search(r"\bGLOB(_RECURSE)?\b", text, re.I):
                dirs.add(os.path.dirname(f))
    return dirs


def suite_count(twister_json):
    """Number of test suites a Twister run selected."""
    return len(json.loads(Path(twister_json).read_text()).get("testsuites", []))


def classify(path, files, headers, test_dirs=(), glob_dirs=()):
    """Return why `path` may affect BH, or None if it cannot."""
    if match_any(path, IGNORE):
        return None
    if match_any(path, ALWAYS):
        return "always-run path"
    if path in headers:
        return "header included by a BH source"
    if path not in files and path.endswith(SOURCE_EXT):
        for d in glob_dirs:
            if path.startswith(d + "/"):
                return f"new source in a globbed BH source dir ({d})"
    for d in test_dirs:
        if path == d or path.startswith(d + "/"):
            return f"part of a test the BH hardware jobs run ({d})"
    if selects_tests(path):
        return "can change which tests Twister selects for BH"
    if path.startswith("dts/bindings/") and path.endswith((".yaml", ".yml")):
        return "devicetree binding"  # found by directory, so maybe not in the graph
    if path in files:
        return "in BH build graph"
    return None


def git(repo, *args):
    return subprocess.check_output(["git", *args], cwd=repo, text=True).strip()


def graph_dir(repo):
    """Where the base graph lives: next to the checkout, like the Zephyr workspace."""
    return repo.parent / "bh-base"


def changed_files(repo, base, head):
    return git(repo, "diff", "--name-only", "--no-renames", f"{base}...{head}").split()


def quick_decision(changed):
    """Decide from file names alone, without any build graph, when possible.

    false:   every changed file is ignorable (docs).
    true:    some changed file always matters (west.yml, harness, CI).
    unknown: needs the build-graph analysis.
    """
    if not changed:
        return "unknown"
    if any(match_any(p, ALWAYS) and not match_any(p, IGNORE) for p in changed):
        return "true"
    if all(match_any(p, IGNORE) for p in changed):
        return "false"
    return "unknown"


def configure(repo):
    """Build the base graph for the checked-out commit."""
    return configure_boards(repo, graph_dir(repo), smoke_boards(repo))


def ensure_graph(repo, base, head):
    """Make sure the base graph exists, configuring the merge base if not.

    CI restores it from the cache that bh-graph-cache.yml fills; without a hit
    the merge base is checked out here, which takes several minutes.
    """
    if (graph_dir(repo) / MANIFEST).is_file():
        return True
    print("base graph not cached; configuring the merge base", file=sys.stderr)
    merge_base = git(repo, "merge-base", base, head)
    original = git(repo, "rev-parse", "HEAD")
    git(repo, "checkout", "--detach", merge_base)
    try:
        return configure(repo)
    finally:
        git(repo, "checkout", "--detach", original)


def analyze(repo, base, head):
    """Return True if the change base...head can affect BH."""
    changed = changed_files(repo, base, head)
    quick = quick_decision(changed)
    if quick != "unknown":
        print(
            f"{len(changed)} changed files -> {quick} (by file name)", file=sys.stderr
        )
        return quick == "true"
    if not ensure_graph(repo, base, head):
        print(
            "could not build the base graph; assuming BH is affected", file=sys.stderr
        )
        return True
    files, headers, test_dirs = load_inputs(graph_dir(repo))
    glob_dirs = glob_source_dirs(repo, files)
    hits = {}
    for p in changed:
        why = classify(p, files, headers, test_dirs, glob_dirs)
        if why:
            hits[p] = why
    print(
        f"{len(changed)} changed, build graph has {len(files)} repo files",
        file=sys.stderr,
    )
    for p in changed:
        print(
            f"  {'BH' if p in hits else '--'} {p}  {hits.get(p, '')}", file=sys.stderr
        )
    return bool(hits)


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument(
        "--quick",
        action="store_true",
        help="only decide from file names: print decision=true|false|unknown",
    )
    mode.add_argument(
        "--configure",
        action="store_true",
        help="only build the base graph for the checked-out commit",
    )
    args = ap.parse_args()

    repo = Path(git(".", "rev-parse", "--show-toplevel"))
    base = os.environ.get("BASE_SHA") or "origin/main"
    head = os.environ.get("HEAD_SHA") or "HEAD"

    if args.configure:
        sys.exit(0 if configure(repo) else 1)
    if args.quick:
        print(f"decision={quick_decision(changed_files(repo, base, head))}")
    else:
        print(f"affected={'true' if analyze(repo, base, head) else 'false'}")


if __name__ == "__main__":
    main()
