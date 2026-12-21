#!/usr/bin/env python3
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
"""
orion_slt_dmc_recover -- one-click DMC firmware + SPI boot-fs update for an
Orion SLT board, driven over SWD through an ST-Link.

This is a thin wrapper around the unmodified upstream recovery tool
(tt-system-firmware scripts/tooling/blackhole_recovery/recover-blackhole.py,
vendored under vendor/tt-system-firmware) plus the matching recovery bundle
(fw-pack-v19.17.2-recovery, orion_slt entry only) and the STM32G0 CMSIS pack.

What it does, in order:
  1. Finds exactly one ST-Link (or uses --adapter-id).
  2. Backs up DMC internal flash (512 KiB) and the SPI boot fs to a
     timestamped output folder.
  3. Runs the upstream recovery with --force: chip-erase, program the
     recovery hex (boot fs + MCUboot + DMFW), reset.
  4. Reads both flashes back and checks the DMFW version (MCUboot header
     + "DMFW VERSION x.y.z" string), the boot-fs descriptor table, the
     boardcfg board id, and byte-compares against the programmed image.
  5. Optionally checks that the card re-enumerates on PCIe (non-fatal).

Every on-target step runs in a child process with a hard timeout, so a hung
probe or flash loader cannot wedge the station forever.

Exit codes are listed in EXIT_* below and printed by --help.
"""

# The bundle's generated *_pb2.py files require the pure-python protobuf
# backend. This MUST be set before google.protobuf is imported anywhere.
import os  # noqa: E402

os.environ["PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION"] = "python"

import argparse  # noqa: E402
import datetime  # noqa: E402
import importlib.util  # noqa: E402
import json  # noqa: E402
import logging  # noqa: E402
import re  # noqa: E402
import shutil  # noqa: E402
import signal  # noqa: E402
import struct  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import tarfile  # noqa: E402
import threading  # noqa: E402
import time  # noqa: E402
from pathlib import Path  # noqa: E402

TOOL_NAME = "orion-slt-dmc-recover"
TOOL_VERSION = "0.1.1"
BOARD = "orion_slt"
PROTOBUF_BOARD = "ORION_SLT"
UPI = 0x37
PYOCD_TARGET = "STM32G0B1CEUx"

# DMC = STM32G0B1CE: 512 KiB internal flash. MCUboot at the base, DMFW slot
# at +0x10000 (verified against the v19.17.2 recovery hex; re-validated at
# runtime against the bundled hex, see expected_summary()).
DMC_FLASH_BASE = 0x08000000
DMC_FLASH_SIZE = 0x80000
DMC_DMFW_SLOT = 0x08010000
MCUBOOT_MAGIC = 0x96F3B83D
MCUBOOT_TRAILER_MAGIC = bytes.fromhex("77c295f360d2ef7f3552500f2cb67980")
SPI_SECTOR = 0x1000
DMFW_VERSION_RE = re.compile(rb"DMFW VERSION (\d+\.\d+\.\d+)")

# Exit codes (also in README.md)
EXIT_OK = 0
EXIT_USAGE = 2
EXIT_NO_PROBE = 3
EXIT_MULTIPLE_PROBES = 4
EXIT_NOT_ROOT = 5
EXIT_PREFLASH_FAILED = 6  # flash untouched: probe/backup/prep problem
EXIT_ERASED_NOT_PROGRAMMED = 7  # board is blank: RE-RUN THE TOOL
EXIT_VERIFY_MISMATCH = 8  # programmed, but readback does not match
EXIT_TIMEOUT = 9  # a stage hit its hard timeout (log says if flash was touched)
EXIT_VERIFY_READBACK_FAILED = 10  # programmed, but could not read back

EXIT_HELP = {
    EXIT_OK: "success (PCIe re-enumeration problems are a warning only)",
    EXIT_USAGE: "bad arguments",
    EXIT_NO_PROBE: "no ST-Link found",
    EXIT_MULTIPLE_PROBES: "more than one ST-Link found; pass --adapter-id",
    EXIT_NOT_ROOT: "must run as root (USB + PCIe rescan)",
    EXIT_PREFLASH_FAILED: "failed before touching flash (SWD/backup/prep) - board unchanged",
    EXIT_ERASED_NOT_PROGRAMMED: "flash erased but not programmed - board is blank, RE-RUN",
    EXIT_VERIFY_MISMATCH: "programmed, but readback verification failed",
    EXIT_TIMEOUT: "a stage timed out (see log for whether flash was touched)",
    EXIT_VERIFY_READBACK_FAILED: "programmed, but post-flash readback failed",
}

# Child-stage exit codes (internal)
STAGE_OK = 0
STAGE_RECOVER_PCIE_WAIT_FAILED = 22
STAGE_RECOVER_NOT_PROGRAMMED = 23
STAGE_VERIFY_MISMATCH = 30
STAGE_VERIFY_READBACK_FAILED = 31

# Hard timeouts per stage, seconds (scaled by --timeout-scale)
TIMEOUTS = {
    "backup": 1200,  # SPI readback through the FLM is slow over SWD
    "recover": 900,  # erase+program is ~80 s; includes PCIe wait + retries
    "verify": 1200,
    "pcie": 120,
}

log = logging.getLogger(TOOL_NAME)


# ----------------------------------------------------------------------------
# Resource location (source tree vs PyInstaller onefile)
# ----------------------------------------------------------------------------
def resource_root() -> Path:
    base = getattr(sys, "_MEIPASS", None)
    if base:
        return Path(base) / "vendor"
    return Path(__file__).resolve().parent / "vendor"


def res_paths():
    root = resource_root()
    ttsf = root / "tt-system-firmware"
    return {
        "root": root,
        "ttsf": ttsf,
        "scripts": ttsf / "scripts",
        "recover_py": ttsf
        / "scripts"
        / "tooling"
        / "blackhole_recovery"
        / "recover-blackhole.py",
        "bundle": next((root / "bundle").glob("*.tar.gz")),
        "pack": next((root / "packs").glob("*.pack")),
    }


def self_cmd():
    """Command prefix that re-invokes this program (frozen or script)."""
    if getattr(sys, "frozen", False):
        return [sys.executable]
    return [sys.executable, str(Path(__file__).resolve())]


# ----------------------------------------------------------------------------
# Upstream loader (unchanged recover-blackhole.py)
# ----------------------------------------------------------------------------
def load_upstream(workdir: Path):
    """Import the vendored recover-blackhole.py as a module.

    Side effects mirror what the upstream script does for itself: it appends
    its scripts/ dir to sys.path and imports pyocd_utils/pcie_utils/
    tt_boot_fs/encode_spirom_bins from there. We additionally expose the
    bundle's generated protobuf modules (upstream does the same in main()).
    """
    rp = res_paths()
    proto_dir = workdir / "bundle" / BOARD / "python_proto_files"
    for p in (str(rp["scripts"]), str(proto_dir)):
        if p not in sys.path:
            sys.path.append(p)
    if "recover_blackhole" in sys.modules:
        return sys.modules["recover_blackhole"]
    spec = importlib.util.spec_from_file_location("recover_blackhole", rp["recover_py"])
    mod = importlib.util.module_from_spec(spec)
    sys.modules["recover_blackhole"] = mod
    spec.loader.exec_module(mod)
    return mod


def load_pack_targets():
    """Make the STM32G0B1 target available offline from the bundled .pack."""
    from pyocd.target import TARGET
    from pyocd.target.pack.pack_target import PackTargets

    if PYOCD_TARGET.lower() not in TARGET:
        PackTargets.populate_targets_from_pack([str(res_paths()["pack"])])
    if PYOCD_TARGET.lower() not in TARGET:
        raise RuntimeError(f"target {PYOCD_TARGET} not found in bundled CMSIS pack")


def _hidden_imports_for_pyinstaller():  # pragma: no cover
    """Never called. Lets PyInstaller's static analysis see everything that
    the vendored scripts (loaded at runtime from the data dir) import."""
    import intelhex  # noqa: F401
    import jsonschema  # noqa: F401
    import pykwalify.core  # noqa: F401
    import imgtool.image  # noqa: F401
    import yaml  # noqa: F401
    import usb.core  # noqa: F401
    import libusb_package  # noqa: F401
    import pyluwen  # noqa: F401
    import google.protobuf.text_format  # noqa: F401
    import google.protobuf.runtime_version  # noqa: F401
    import pyocd.core.helpers  # noqa: F401
    import pyocd.core.exceptions  # noqa: F401
    import pyocd.flash.file_programmer  # noqa: F401
    import pyocd.flash.eraser  # noqa: F401
    import pyocd.target.pack.flash_algo  # noqa: F401
    import pyocd.target.pack.pack_target  # noqa: F401
    import pyocd.core.memory_map  # noqa: F401
    import pyocd.probe.stlink_probe  # noqa: F401


# ----------------------------------------------------------------------------
# Image analysis helpers (pure functions over bytes)
# ----------------------------------------------------------------------------
def parse_mcuboot_header(blob: bytes, off: int):
    if off + 32 > len(blob):
        return None
    magic, load, hdr, _ptlv, img, flags, maj, mi, rev, bld = struct.unpack_from(
        "<IIHHIIBBHI", blob, off
    )
    if magic != MCUBOOT_MAGIC:
        return None
    return {
        "version": f"{maj}.{mi}.{rev}",
        "build": bld,
        "hdr_size": hdr,
        "img_size": img,
        "flags": flags,
        "load_addr": load,
    }


def analyze_dmc(blob: bytes) -> dict:
    info = {"size": len(blob)}
    hdr = parse_mcuboot_header(blob, DMC_DMFW_SLOT - DMC_FLASH_BASE)
    info["dmfw_slot_header"] = hdr
    m = DMFW_VERSION_RE.search(blob)
    info["dmfw_version_string"] = m.group(1).decode() if m else None
    info["blank"] = all(b == 0xFF for b in blob[:0x1000])
    return info


def decode_board_id(boardcfg: bytes):
    """boardcfg is a serialized ReadOnly protobuf padded to 4 bytes with
    0x00,0x01,0x02.. (see encode_spirom_bins.check_encode_pad_message)."""
    try:
        import read_only_pb2  # from the bundle's python_proto_files
    except ImportError:
        return None
    for strip in range(0, 5):
        try:
            msg = read_only_pb2.ReadOnly.FromString(boardcfg[: len(boardcfg) - strip])
            return msg.board_id
        except Exception:
            continue
    return None


def analyze_spi(blob: bytes, tt_boot_fs) -> dict:
    info = {"size": len(blob), "blank": all(b == 0xFF for b in blob[:0x1000])}
    fs = tt_boot_fs.BootFs.from_binary(blob)  # raises on bad descriptors/CRCs
    entries = {}
    for tag, e in fs.entries.items():  # includes the fixed-offset "failover" entry
        entries[tag] = {"spi_addr": e.spi_addr, "size": len(e.data)}
    info["entries"] = entries
    bc = fs.entries.get("boardcfg")
    info["boardcfg"] = bc.data if bc else None
    info["board_id"] = decode_board_id(bc.data) if bc else None
    dm = fs.entries.get("dmfwimg")
    info["dmfwimg_header"] = parse_mcuboot_header(dm.data, 0) if dm else None
    return info


def hex_segments(ih, lo, hi):
    return [(s, e) for s, e in ih.segments() if s >= lo and e <= hi]


def compare_segments(ih, blob: bytes, base: int, lo: int, hi: int):
    """Byte-compare every hex segment in [lo,hi) against blob[addr-base]."""
    results = []
    for s, e in hex_segments(ih, lo, hi):
        expected = ih.tobinstr(start=s, end=e - 1)
        actual = bytes(blob[s - base : e - base])
        if len(actual) != len(expected):
            results.append((s, e, -1))
            continue
        bad = sum(1 for a, b in zip(actual, expected) if a != b)
        results.append((s, e, bad))
    return results


def normalize_first_boot(exp, dmc: bytes, spi: bytes):
    """Undo the SPI changes a healthy first boot makes, so the readback can be
    compared with the programmed image. Returns (spi, notes).

    The board boots between programming and readback, and two things happen:
      * The DMC MCUboot (swap-using-offset) installs the staged DMFW. That
        leaves the image at the start of the update slot (tag "dmfw", one
        sector below where it was staged as "dmfwimg"), padded with 0xFF to a
        sector boundary, and erases the slot's trailer magic ("dmfwtail").
      * copy_done and image_ok in the SMC image trailer ("maintail") go from
        0xFF to 0x01.

    Only that exact result is undone, and the DMFW part only as a whole and
    only if the DMC slot holds the same image. Anything else is left alone, so
    the checks that follow report it as a mismatch.
    """
    ih, entries = exp["ih"], exp["spi"]["entries"]
    out, notes = bytearray(spi), []

    def want(lo, hi):
        return ih.tobinstr(start=lo, end=hi - 1)

    def tail_end(tag):
        end = entries[tag]["spi_addr"] + entries[tag]["size"]
        if want(end - 16, end) != MCUBOOT_TRAILER_MAGIC:
            raise RuntimeError(
                f"bundled hex has no MCUboot trailer magic at the end of {tag}"
            )
        return end

    slot = entries["dmfw"]["spi_addr"]
    staged, size = entries["dmfwimg"]["spi_addr"], entries["dmfwimg"]["size"]
    image = want(staged, staged + size)
    installed = image + b"\xff" * (-size % SPI_SECTOR)
    magic = tail_end("dmfwtail") - 16
    off = DMC_DMFW_SLOT - DMC_FLASH_BASE
    if (
        spi[slot : slot + len(installed)] == installed
        and spi[magic : magic + 16] == b"\xff" * 16
        and dmc[off : off + size] == image
    ):
        out[slot : slot + len(installed)] = want(slot, slot + len(installed))
        out[magic : magic + 16] = MCUBOOT_TRAILER_MAGIC
        notes.append(
            f"DMC MCUboot installed the staged DMFW (update slot {slot:#x}, trailer {magic:#x})"
        )

    end = tail_end("maintail")
    for name, addr in (("copy_done", end - 32), ("image_ok", end - 24)):
        if spi[addr : addr + 1] == b"\x01" and want(addr, addr + 1) == b"\xff":
            out[addr] = 0xFF
            notes.append(f"SMC image trailer {name} set ({addr:#x})")
    return bytes(out), notes


def fmt_cmp(results):
    lines = []
    for s, e, bad in results:
        tag = "OK" if bad == 0 else ("SHORT" if bad < 0 else f"{bad} bytes differ")
        lines.append(f"    {s:#010x}-{e:#010x} ({e - s:#8x}): {tag}")
    return "\n".join(lines)


# ----------------------------------------------------------------------------
# Work directory preparation (parent process)
# ----------------------------------------------------------------------------
def prepare_workdir(outdir: Path, board_id: int):
    """Extract the bundle, patch the board id into a copy of the recovery hex
    (exactly like the upstream will do at program time), and return the
    expected-image summary."""
    rp = res_paths()
    workdir = outdir / "work"
    bdir = workdir / "bundle"
    bdir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(rp["bundle"], "r:gz") as tar:
        tar.extractall(path=bdir, filter="data")
    rev = (
        ((bdir / "git_revision.txt").read_text().strip() or "n/a")
        if (bdir / "git_revision.txt").exists()
        else "n/a"
    )
    log.info("Bundle: %s (git_revision %s)", rp["bundle"].name, rev)
    log.info(
        "Upstream: %s", " ".join((rp["ttsf"] / "VENDORED_FROM.txt").read_text().split())
    )
    log.info("CMSIS pack: %s", rp["pack"].name)

    rb = load_upstream(workdir)
    # Produce the expected image the same way upstream will: copy + patch.
    exp_dir = workdir / "expected"
    exp_dir.mkdir(exist_ok=True)
    src_hex = bdir / BOARD / "tt_boot_fs_recovery.hex"
    exp_hex = exp_dir / "tt_boot_fs_recovery.hex"
    shutil.copy(src_hex, exp_hex)
    rb.set_board_serial(str(exp_hex), PROTOBUF_BOARD, board_id)
    return workdir, exp_hex


def expected_summary(exp_hex: Path, tt_boot_fs):
    from intelhex import IntelHex

    ih = IntelHex(str(exp_hex))
    segs = ih.segments()
    spi_end = max(e for s, e in segs if e <= DMC_FLASH_BASE)
    spi_end = (spi_end + 0xFFF) & ~0xFFF
    spi_blob = ih.tobinstr(start=0, end=spi_end - 1)
    dmc_blob = ih.tobinstr(
        start=DMC_FLASH_BASE, end=DMC_FLASH_BASE + DMC_FLASH_SIZE - 1
    )
    dmc = analyze_dmc(dmc_blob)
    spi = analyze_spi(spi_blob, tt_boot_fs)
    if not dmc["dmfw_slot_header"]:
        raise RuntimeError(f"bundled hex has no MCUboot header at {DMC_DMFW_SLOT:#x}")
    if not dmc["dmfw_version_string"]:
        raise RuntimeError("bundled hex has no 'DMFW VERSION' string")
    return {"ih": ih, "spi_end": spi_end, "dmc": dmc, "spi": spi}


def log_expected(exp):
    dmc, spi = exp["dmc"], exp["spi"]
    log.info("Expected after update:")
    log.info(
        "  DMC internal flash: MCUboot @%#x, DMFW slot @%#x version %s (string 'DMFW VERSION %s')",
        DMC_FLASH_BASE,
        DMC_DMFW_SLOT,
        dmc["dmfw_slot_header"]["version"],
        dmc["dmfw_version_string"],
    )
    log.info(
        "  SPI boot fs: %d entries, %#x bytes programmed region, board_id %s",
        len(spi["entries"]),
        exp["spi_end"],
        f"{spi['board_id']:#x}" if spi["board_id"] is not None else "?",
    )
    for tag, e in spi["entries"].items():
        log.info("    %-9s @%#08x %7d bytes", tag, e["spi_addr"], e["size"])
    if spi["dmfwimg_header"]:
        log.info(
            "    dmfwimg MCUboot header version %s", spi["dmfwimg_header"]["version"]
        )


# ----------------------------------------------------------------------------
# Probe handling
# ----------------------------------------------------------------------------
def list_probes():
    from pyocd.core.helpers import ConnectHelper

    return ConnectHelper.get_all_connected_probes(
        blocking=False, print_wait_message=False
    )


def select_probe(adapter_id):
    try:
        probes = list_probes()
    except Exception as e:  # libusb missing, permissions, ...
        log.error("Could not enumerate debug probes: %s", e)
        return None, EXIT_NO_PROBE
    for p in probes:
        log.info("Probe: %s  [%s]", p.unique_id, p.description)
    if adapter_id:
        match = [p for p in probes if p.unique_id == adapter_id]
        if not match:
            log.error(
                "No probe with unique id %s (connected: %s)",
                adapter_id,
                ", ".join(p.unique_id for p in probes) or "none",
            )
            return None, EXIT_NO_PROBE
        return adapter_id, EXIT_OK
    if len(probes) == 0:
        log.error(
            "No ST-Link / debug probe found. Check USB cable, udev rules, or run as root."
        )
        return None, EXIT_NO_PROBE
    if len(probes) > 1:
        log.error(
            "%d probes connected; pass --adapter-id <serial> to choose one:",
            len(probes),
        )
        for p in probes:
            log.error("    --adapter-id %s   (%s)", p.unique_id, p.description)
        return None, EXIT_MULTIPLE_PROBES
    return probes[0].unique_id, EXIT_OK


# ----------------------------------------------------------------------------
# Child-stage runner with hard timeout and log tee
# ----------------------------------------------------------------------------
def run_stage(name, args_list, timeout, logfile: Path):
    cmd = self_cmd() + ["--_stage", name] + args_list
    log.info("---- stage %s (timeout %ds) ----", name, timeout)
    log.debug("cmd: %s", " ".join(cmd))
    env = dict(os.environ, PYTHONUNBUFFERED="1")
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        env=env,
        start_new_session=True,
    )

    def pump():
        buf = b""
        while True:
            chunk = (
                proc.stdout.read1(4096)
                if hasattr(proc.stdout, "read1")
                else proc.stdout.read(4096)
            )
            if not chunk:
                break
            buf += chunk
            while True:
                m = re.search(rb"[\r\n]", buf)
                if not m:
                    break
                line, buf = buf[: m.start()], buf[m.end() :]
                if line.strip():
                    log.info("[%s] %s", name, line.decode(errors="replace").rstrip())
        if buf.strip():
            log.info("[%s] %s", name, buf.decode(errors="replace").rstrip())

    t = threading.Thread(target=pump, daemon=True)
    t.start()
    timed_out = False
    try:
        proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
        log.error("stage %s exceeded %ds hard timeout; killing it", name, timeout)
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except Exception:
            proc.kill()
        proc.wait()
    t.join(timeout=5)
    log.info(
        "---- stage %s exit %s%s ----",
        name,
        proc.returncode,
        " (TIMEOUT)" if timed_out else "",
    )
    return proc.returncode, timed_out


def read_state(workdir: Path) -> dict:
    f = workdir / "state.json"
    try:
        return json.loads(f.read_text())
    except Exception:
        return {}


def mark_state(workdir: Path, key: str):
    f = workdir / "state.json"
    st = read_state(workdir)
    st[key] = time.time()
    f.write_text(json.dumps(st, indent=1))
    print(f"[state] {key}", flush=True)


# ----------------------------------------------------------------------------
# Stages (run in a child process)
# ----------------------------------------------------------------------------
def open_target_session(workdir: Path, adapter_id: str):
    """pyocd session on the DMC with the SPI1 FLM user script loaded, so
    reads at 0x0.. go to the external SPI flash and reads at 0x0800_0000..
    go to the DMC's own internal flash."""
    import pyocd_utils  # vendored

    load_pack_targets()
    cfg = workdir / "bundle" / "pyocd_config_spi1.py"
    session = pyocd_utils.get_session(cfg, adapter_id, True, None)
    session.open()
    return session


def read_block(target, addr, size, label):
    out = bytearray()
    chunk = 0x10000
    t0 = time.time()
    while len(out) < size:
        n = min(chunk, size - len(out))
        out += bytes(target.read_memory_block8(addr + len(out), n))
        pct = 100 * len(out) // size
        print(
            f"  reading {label}: {len(out):#x}/{size:#x} ({pct}%) {time.time() - t0:.0f}s",
            flush=True,
        )
    return bytes(out)


def dump_flashes(workdir: Path, adapter_id: str, dest: Path, spi_size: int):
    """Halt the DMC, read SPI + DMC flash to files, then reset and resume."""
    dest.mkdir(parents=True, exist_ok=True)
    session = open_target_session(workdir, adapter_id)
    try:
        target = session.board.target
        # Halt so DMFW is not driving the shared SPI bus while the FLM reads it
        target.reset_and_halt()
        dmc = read_block(target, DMC_FLASH_BASE, DMC_FLASH_SIZE, "DMC flash")
        (dest / "dmc_flash_0x08000000.bin").write_bytes(dmc)
        spi = read_block(target, 0x0, spi_size, "SPI boot fs")
        (dest / "spi_bootfs_0x0.bin").write_bytes(spi)
        target.reset_and_halt()
        target.resume()
    finally:
        session.close()
    return dmc, spi


def stage_backup(a):
    workdir = Path(a._workdir)
    exp = expected_summary(
        workdir / "expected" / "tt_boot_fs_recovery.hex", _tt_boot_fs(workdir)
    )
    dest = workdir.parent / "backup"
    dmc, spi = dump_flashes(workdir, a.adapter_id, dest, exp["spi_end"])
    print(f"Backup written to {dest}")
    print(f"  DMC flash  : {len(dmc):#x} bytes, {describe_dmc(analyze_dmc(dmc))}")
    try:
        s = analyze_spi(spi, _tt_boot_fs(workdir))
        bid = f"{s['board_id']:#x}" if s["board_id"] is not None else "?"
        print(f"  SPI bootfs : {len(spi):#x} bytes, valid boot fs, board_id {bid}")
        if s["dmfwimg_header"]:
            print(f"               dmfwimg version {s['dmfwimg_header']['version']}")
    except Exception as e:
        print(f"  SPI bootfs : {len(spi):#x} bytes, not a valid boot fs ({e})")
    return STAGE_OK


def describe_dmc(info):
    if info["blank"]:
        return "BLANK (0xFF)"
    h = info["dmfw_slot_header"]
    v = info["dmfw_version_string"]
    return f"DMFW slot header {'v' + h['version'] if h else 'MISSING'}, version string {v or 'MISSING'}"


def _tt_boot_fs(workdir):
    load_upstream(workdir)
    import tt_boot_fs

    return tt_boot_fs


def stage_recover(a):
    workdir = Path(a._workdir)
    rb = load_upstream(workdir)
    load_pack_targets()

    class _Eraser(rb.FlashEraser):
        def erase(self, *args, **kw):
            mark_state(workdir, "erase_started")
            r = super().erase(*args, **kw)
            mark_state(workdir, "erase_done")
            return r

    class _Programmer(rb.FileProgrammer):
        def program(self, *args, **kw):
            mark_state(workdir, "program_started")
            r = super().program(*args, **kw)
            mark_state(workdir, "program_done")
            return r

    rb.FlashEraser = _Eraser
    rb.FileProgrammer = _Programmer

    bundle_tar = str(res_paths()["bundle"])
    sys.argv = [
        "recover-blackhole.py",
        bundle_tar,
        BOARD,
        "--force",
        "--no-prompt",
        "--adapter-id",
        a.adapter_id,
        "--board-id",
        f"{int(a.board_id, 0):#x}",
    ]
    print("upstream argv:", " ".join(sys.argv), flush=True)
    try:
        rb.main()
    except RuntimeError as e:
        st = read_state(workdir)
        if "did not recover" in str(e) and "program_done" in st:
            print(f"upstream: {e}")
            print(
                "Flash programming completed; only the PCIe re-enumeration wait failed."
            )
            return STAGE_RECOVER_PCIE_WAIT_FAILED
        raise
    if "program_done" not in read_state(workdir):
        print("upstream returned without programming (see messages above)")
        return STAGE_RECOVER_NOT_PROGRAMMED
    return STAGE_OK


def stage_verify(a):
    workdir = Path(a._workdir)
    tbf = _tt_boot_fs(workdir)
    exp = expected_summary(workdir / "expected" / "tt_boot_fs_recovery.hex", tbf)
    dest = workdir.parent / "readback"
    try:
        dmc, spi = dump_flashes(workdir, a.adapter_id, dest, exp["spi_end"])
    except Exception as e:
        print(f"readback failed: {e!r}")
        return STAGE_VERIFY_READBACK_FAILED
    ok = verify_images(exp, dmc, spi, tbf)
    print("VERIFY RESULT:", "PASS" if ok else "FAIL")
    return STAGE_OK if ok else STAGE_VERIFY_MISMATCH


def verify_images(exp, dmc: bytes, spi: bytes, tbf) -> bool:
    """Check a readback of both flashes against the programmed image."""
    ok = True
    ih = exp["ih"]

    def check(cond, msg):
        nonlocal ok
        print(("  PASS  " if cond else "  FAIL  ") + msg)
        ok = ok and bool(cond)

    print("DMC internal flash:")
    d = analyze_dmc(dmc)
    ev = exp["dmc"]["dmfw_slot_header"]["version"]
    check(not d["blank"], "flash is not blank")
    check(
        d["dmfw_slot_header"] and d["dmfw_slot_header"]["version"] == ev,
        f"MCUboot header at {DMC_DMFW_SLOT:#x} version == {ev} "
        f"(got {d['dmfw_slot_header']['version'] if d['dmfw_slot_header'] else 'none'})",
    )
    check(
        d["dmfw_version_string"] == exp["dmc"]["dmfw_version_string"],
        f"'DMFW VERSION {exp['dmc']['dmfw_version_string']}' string present (got {d['dmfw_version_string']})",
    )
    cmp_mcuboot = compare_segments(
        ih, dmc, DMC_FLASH_BASE, DMC_FLASH_BASE, DMC_DMFW_SLOT
    )
    check(
        all(bad == 0 for _, _, bad in cmp_mcuboot),
        "MCUboot region byte-identical to image\n" + fmt_cmp(cmp_mcuboot),
    )
    cmp_dmfw = compare_segments(
        ih, dmc, DMC_FLASH_BASE, DMC_DMFW_SLOT, DMC_FLASH_BASE + DMC_FLASH_SIZE
    )
    check(
        all(bad == 0 for _, _, bad in cmp_dmfw),
        "DMFW image byte-identical to image\n" + fmt_cmp(cmp_dmfw),
    )

    print("SPI boot fs:")
    spi, notes = normalize_first_boot(exp, dmc, spi)
    for n in notes:
        print(f"  INFO  expected first-boot change: {n}")
    try:
        s = analyze_spi(spi, tbf)
    except Exception as e:
        check(False, f"boot fs parses with valid descriptors/CRCs ({e})")
        s = None
    if s:
        check(True, f"boot fs parses: {len(s['entries'])} entries + failover, CRCs OK")
        check(
            set(s["entries"]) == set(exp["spi"]["entries"]),
            f"entry set matches image ({', '.join(s['entries'])})",
        )
        check(
            s["boardcfg"] == exp["spi"]["boardcfg"], "boardcfg bytes identical to image"
        )
        eb = exp["spi"]["board_id"]
        check(
            s["board_id"] == eb,
            f"board_id == {eb:#x} (got {s['board_id']:#x})"
            if s["board_id"] is not None and eb is not None
            else f"board_id decodes (expected {eb}, got {s['board_id']})",
        )
        dv = s["dmfwimg_header"]["version"] if s["dmfwimg_header"] else None
        check(dv == ev, f"dmfwimg MCUboot header version == {ev} (got {dv})")
    cmp_fd = compare_segments(ih, spi, 0, 0, 0x14000)
    check(
        all(bad == 0 for _, _, bad in cmp_fd),
        "descriptor table / failover / rx-training identical to image\n"
        + fmt_cmp(cmp_fd),
    )
    cmp_all = compare_segments(ih, spi, 0, 0, exp["spi_end"])
    bad_total = sum(max(b, 0) for _, _, b in cmp_all)
    check(
        all(bad == 0 for _, _, bad in cmp_all),
        f"all SPI segments byte-identical to image, apart from first-boot changes above "
        f"({bad_total} bytes differ)\n" + fmt_cmp(cmp_all),
    )
    return ok


def stage_pcie(a):
    """Non-fatal: is the card back on PCIe with the expected board id?"""
    workdir = Path(a._workdir)
    load_upstream(workdir)
    import pcie_utils
    import pyluwen

    expected = int(a.board_id, 0)
    deadline = time.time() + TIMEOUTS["pcie"] * 0.8
    # The verify stage resets the board, so the card can still be listed but
    # read as all 0xFF until it is removed and rescanned. Leave time between
    # rescans for the link to train.
    next_rescan = time.time() + 10
    while time.time() < deadline:
        try:
            missing = not Path("/dev/tenstorrent/0").exists()
            if missing or time.time() >= next_rescan:
                print(
                    f"PCIe: card {'missing' if missing else 'not responding'}, removing and rescanning"
                )
                pcie_utils.rescan_pcie()
                next_rescan = time.time() + 20
                time.sleep(2)
                continue
            chip = pyluwen.detect_chips()[0]
            if pcie_utils.ping_arc(chip, 0) and pcie_utils.ping_dmc(chip, 0):
                bid = chip.get_telemetry().board_id
                print(
                    f"PCIe: card present, ARC+DMC ping OK, telemetry board_id {bid:#x} "
                    f"({'matches' if bid == expected else 'DOES NOT MATCH'} expected {expected:#x})"
                )
                return STAGE_OK if bid == expected else 1
        except Exception as e:
            print(f"PCIe: not ready yet ({e})")
        time.sleep(3)
    print("PCIe: card did not become responsive in time")
    return 1


STAGES = {
    "backup": stage_backup,
    "recover": stage_recover,
    "verify": stage_verify,
    "pcie": stage_pcie,
}


def run_child_stage(a):
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except Exception:
        pass
    logging.basicConfig(
        level=logging.INFO,
        stream=sys.stdout,
        format="%(name)s: %(levelname)s: %(message)s",
    )
    try:
        return STAGES[a._stage](a)
    except SystemExit as e:
        return int(e.code or 0)
    except Exception as e:
        import traceback

        traceback.print_exc()
        print(f"stage {a._stage} failed: {e!r}")
        return 1


# ----------------------------------------------------------------------------
# Top-level flow (parent process)
# ----------------------------------------------------------------------------
def compute_board_id(a):
    if a.board_id:
        return int(a.board_id, 0)
    bid = (UPI << 36) | (1 << 32)
    if a.pcb_id:
        pcb = int(a.pcb_id, 16)
        if not 0 <= pcb <= 0xFFFFFFFF:
            raise ValueError("--pcb-id must fit in 32 bits")
        bid |= pcb
    return bid


def setup_logging(outdir: Path, verbose: int):
    outdir.mkdir(parents=True, exist_ok=True)
    logfile = outdir / f"{TOOL_NAME}.log"
    fmt = logging.Formatter("%(asctime)s %(levelname)-7s %(message)s", "%H:%M:%S")
    root = logging.getLogger()
    root.setLevel(logging.DEBUG)
    fh = logging.FileHandler(logfile)
    fh.setFormatter(fmt)
    fh.setLevel(logging.DEBUG)
    ch = logging.StreamHandler(sys.stdout)
    ch.setFormatter(fmt)
    ch.setLevel(logging.DEBUG if verbose else logging.INFO)
    root.addHandler(fh)
    root.addHandler(ch)
    # pyocd/pyusb chatter in the parent is not interesting unless -v
    for n in ("pyocd", "usb"):
        logging.getLogger(n).setLevel(logging.DEBUG if verbose > 1 else logging.WARNING)
    return logfile


def build_parser():
    epilog = "exit codes:\n" + "\n".join(f"  {k:>2}  {v}" for k, v in EXIT_HELP.items())
    p = argparse.ArgumentParser(
        prog=TOOL_NAME,
        description=f"Update DMC firmware + SPI boot fs on an Orion SLT board via ST-Link ({TOOL_NAME} {TOOL_VERSION})",
        epilog=epilog,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    p.add_argument(
        "--adapter-id",
        help="ST-Link serial (required if more than one probe is connected)",
    )
    p.add_argument(
        "--list-probes",
        action="store_true",
        help="list connected debug probes and exit",
    )
    p.add_argument(
        "--dry-run",
        action="store_true",
        help="do everything except erase/program: prepare image, list probes, back up flash",
    )
    g = p.add_mutually_exclusive_group()
    g.add_argument(
        "--pcb-id",
        metavar="HEX",
        help="PCB id, e.g. 1234 -> board id (0x37<<36)|(1<<32)|0x1234",
    )
    g.add_argument(
        "--board-id",
        metavar="INT",
        help="raw board id to program (default 0x37100000000)",
    )
    p.add_argument(
        "--out-dir",
        help="output folder for log/backup/readback (default ./orion_slt_dmc_<timestamp>)",
    )
    p.add_argument(
        "--skip-backup",
        action="store_true",
        help="do not back up flash first (not recommended)",
    )
    p.add_argument(
        "--skip-pcie-check",
        action="store_true",
        help="skip the final (non-fatal) PCIe check",
    )
    p.add_argument(
        "--no-root-check",
        action="store_true",
        help="allow running as non-root (needs udev rules; PCIe rescan will fail)",
    )
    p.add_argument(
        "--timeout-scale",
        type=float,
        default=1.0,
        help="multiply all stage timeouts (default 1.0)",
    )
    p.add_argument("--version", action="version", version=f"{TOOL_NAME} {TOOL_VERSION}")
    p.add_argument("-v", "--verbose", action="count", default=0)
    # internal
    p.add_argument("--_stage", help=argparse.SUPPRESS, choices=list(STAGES))
    p.add_argument("--_workdir", help=argparse.SUPPRESS)
    return p


def main(argv=None):
    a = build_parser().parse_args(argv)
    if a._stage:
        return run_child_stage(a)

    if a.list_probes:
        if a.verbose:
            # Diagnostics for a frozen build: which probe drivers got registered
            # and which libusb is in use (an empty list is otherwise ambiguous).
            from pyocd.probe.aggregator import PROBE_CLASSES
            import libusb_package

            print("probe drivers:", ", ".join(sorted(PROBE_CLASSES)))
            print("libusb:", libusb_package.get_library_path())
            load_pack_targets()
            print(f"target {PYOCD_TARGET}: available from bundled pack")
        try:
            probes = list_probes()
        except Exception as e:
            print(f"error enumerating probes: {e}")
            return EXIT_NO_PROBE
        if not probes:
            print("No debug probes found.")
            return EXIT_NO_PROBE
        for p in probes:
            print(f"{p.unique_id}  {p.description}")
        return EXIT_OK

    try:
        board_id = compute_board_id(a)
    except ValueError as e:
        print(f"error: {e}")
        return EXIT_USAGE

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    outdir = Path(a.out_dir) if a.out_dir else Path.cwd() / f"orion_slt_dmc_{stamp}"
    try:
        logfile = setup_logging(outdir, a.verbose)
    except OSError as e:
        if a.out_dir:
            print(f"error: cannot create --out-dir {outdir}: {e}")
            return EXIT_USAGE
        outdir = (
            Path("/tmp") / f"orion_slt_dmc_{stamp}"
        )  # cwd not writable (read-only USB stick?)
        logfile = setup_logging(outdir, a.verbose)
    log.info("%s %s  (%s)", TOOL_NAME, TOOL_VERSION, "DRY RUN" if a.dry_run else "LIVE")
    log.info("Output folder: %s", outdir)
    log.info("Board id to program: %#x", board_id)
    timeouts = {k: int(v * a.timeout_scale) for k, v in TIMEOUTS.items()}

    if os.geteuid() != 0 and not a.no_root_check and not a.dry_run:
        log.error(
            "Run as root (sudo): USB probe access and PCIe rescan need it. (--no-root-check to override)"
        )
        return EXIT_NOT_ROOT
    if os.geteuid() != 0 and a.dry_run:
        log.warning("Not running as root: probe access may fail without udev rules")

    # 1. offline prep: extract bundle, patch board id, summarize expected image
    try:
        workdir, exp_hex = prepare_workdir(outdir, board_id)
        load_pack_targets()
        import tt_boot_fs

        exp = expected_summary(exp_hex, tt_boot_fs)
        log_expected(exp)
        log.info("pyocd target %s resolved from bundled pack", PYOCD_TARGET)
    except Exception as e:
        log.exception("Preparation failed: %s", e)
        return EXIT_PREFLASH_FAILED
    stage_args = ["--_workdir", str(workdir), "--board-id", f"{board_id:#x}"]

    # 2. probe
    adapter_id, rc = select_probe(a.adapter_id)
    if rc != EXIT_OK:
        if a.dry_run:
            log.info(
                "DRY RUN complete: offline preparation OK; no probe, so on-target steps were skipped."
            )
            return EXIT_OK
        return rc
    log.info("Using ST-Link %s", adapter_id)
    stage_args += ["--adapter-id", adapter_id]

    # 3. backup
    if not a.skip_backup:
        rc, to = run_stage("backup", stage_args, timeouts["backup"], logfile)
        if rc != STAGE_OK:
            log.error(
                "Backup failed; flash was NOT touched. Check the SWD connection "
                "(ST-Link on the DMC SWD header, board powered) and re-run."
            )
            return EXIT_TIMEOUT if to else EXIT_PREFLASH_FAILED
    if a.dry_run:
        log.info(
            "DRY RUN complete: stopping before erase/program. Backups are in %s",
            outdir / "backup",
        )
        return EXIT_OK

    # 4. recover (erase + program) via unmodified upstream tool
    rc, to = run_stage("recover", stage_args, timeouts["recover"], logfile)
    st = read_state(workdir)
    pcie_warn = False
    if rc == STAGE_RECOVER_PCIE_WAIT_FAILED:
        pcie_warn = True
        log.warning(
            "Programming completed but the upstream PCIe re-enumeration wait failed; verifying flash contents."
        )
    elif rc != STAGE_OK:
        if "program_done" in st:
            log.error(
                "Upstream reported an error after programming completed; verifying flash contents."
            )
        elif "erase_started" in st:
            log.error(
                "FLASH WAS ERASED BUT NOT PROGRAMMED. The board will not boot. Re-run this tool "
                "(backups are in %s).",
                outdir / "backup",
            )
            return EXIT_TIMEOUT if to else EXIT_ERASED_NOT_PROGRAMMED
        else:
            log.error("Recovery failed before the erase step; flash was NOT touched.")
            return EXIT_TIMEOUT if to else EXIT_PREFLASH_FAILED

    # 5. verify by readback
    rc, to = run_stage("verify", stage_args, timeouts["verify"], logfile)
    if rc == STAGE_VERIFY_MISMATCH:
        log.error(
            "Verification FAILED: readback does not match the programmed image. Re-run the tool; "
            "if it fails again the board needs manual debug. Readback is in %s",
            outdir / "readback",
        )
        return EXIT_VERIFY_MISMATCH
    if rc != STAGE_OK:
        log.error(
            "Could not read flash back after programming (SWD problem?). The flash was programmed "
            "without error, but is unverified."
        )
        return EXIT_TIMEOUT if to else EXIT_VERIFY_READBACK_FAILED

    # 6. optional PCIe check (non-fatal)
    if not a.skip_pcie_check:
        rc, to = run_stage("pcie", stage_args, timeouts["pcie"], logfile)
        pcie_warn = rc != STAGE_OK
    if pcie_warn:
        log.warning(
            "Flash verified OK, but the card did not re-enumerate cleanly on PCIe. "
            "Power-cycle the station and check with tt-smi."
        )
    log.info("SUCCESS: DMC flash + SPI boot fs updated and verified. Log: %s", logfile)
    return EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
