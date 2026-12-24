#!/usr/bin/env python3
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
"""
orion_slt_dmc_recover -- one-click DMC firmware + SPI boot-fs update for an
Orion SLT board, driven over SWD through an ST-Link.

This is a thin wrapper around the unmodified upstream recovery tool
(tt-system-firmware scripts/tooling/blackhole_recovery/recover-blackhole.py,
vendored under vendor/tt-system-firmware) plus the matching recovery bundle
(fw-pack-v19.17.3-recovery, orion_slt entry only) and the STM32G0 CMSIS pack.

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

--downgrade and --restore replace step 3: they write a complete image (the
bundled old firmware, or an earlier backup) and compare the readback before the
board is allowed to boot. See "Downgrade and restore" in README.md.

If the ASIC loses PGOOD after a DMC reset, the tool power cycles the ASIC and
says so in a banner at the end of the run. See "PGOOD recovery" in README.md.

Every on-target step runs in a child process with a hard timeout, so a hung
probe or flash loader cannot wedge the station forever.

Exit codes are listed in EXIT_* below and printed by --help.
"""

# The bundle's generated *_pb2.py files require the pure-python protobuf
# backend. This MUST be set before google.protobuf is imported anywhere.
import os  # noqa: E402

os.environ["PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION"] = "python"

import argparse  # noqa: E402
import dataclasses  # noqa: E402
import datetime  # noqa: E402
import hashlib  # noqa: E402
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
TOOL_VERSION = "0.2.0"
BOARD = "orion_slt"
PROTOBUF_BOARD = "ORION_SLT"
UPI = 0x37
GENERIC_BOARD_ID = (UPI << 36) | (1 << 32)  # what an update without --pcb-id writes
PYOCD_TARGET = "STM32G0B1CEUx"

# DMC = STM32G0B1CE: 512 KiB internal flash. MCUboot at the base, DMFW slot
# at +0x10000 (verified against the v19.17.3 recovery hex; re-validated at
# runtime against the bundled hex, see expected_summary()).
DMC_FLASH_BASE = 0x08000000
DMC_FLASH_SIZE = 0x80000
DMC_DMFW_SLOT = 0x08010000
DMC_SECTOR = 0x800
MCUBOOT_MAGIC = 0x96F3B83D
MCUBOOT_TRAILER_MAGIC = bytes.fromhex("77c295f360d2ef7f3552500f2cb67980")
SPI_SECTOR = 0x1000
SPI_FLASH_SIZE = 0x4000000
DMFW_VERSION_RE = re.compile(rb"DMFW VERSION (\d+\.\d+\.\d+)")

# Boot fs descriptor table: 32-byte entries from 0x0, up to the failover
# descriptor at a fixed offset.
FD_SIZE = 32
FD_TABLE_END = 0x4000
BOARDCFG_MAX = 0x100
MAX_EXTRA_BACKUP = 0x800000

# Layout of backup/, readback/ and image/ in the output folder
DMC_BIN = "dmc_flash_0x08000000.bin"
SPI_BIN = "spi_bootfs_0x0.bin"
MANIFEST = "manifest.json"

# Old firmware for --downgrade, bundled by fetch-inputs.sh
DOWNGRADE_DMC = "bmfw_orion_slt1.bin"
DOWNGRADE_SPI = "image.bin"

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
    EXIT_ERASED_NOT_PROGRAMMED: "flash erased but not (fully) programmed - board will not boot, RE-RUN",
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
    "write": 1800,  # --downgrade/--restore: sector erase, program and readback
    "verify": 1200,
    "pcie": 120,
}

# DMC registers and pins for the PGOOD check (see tt_blackhole_dmc.dtsi)
RCC_IOPENR = 0x40021034  # GPIO port clock enables: bit 2 = C, bit 3 = D
GPIOC = 0x50000800
GPIOD = 0x50000C00
GPIO_MODER, GPIO_IDR, GPIO_BSRR = 0x00, 0x10, 0x18
PGOOD_PIN = 14  # PC14, input
POWERRESET_PIN = 1  # PD1, active low, not used by the DMC firmware

PGOOD_ATTEMPTS = 3
# PGOOD has been seen to fall about 1.4 s after the DMC starts
PGOOD_WATCH = 3.0
POWERRESET_LOW = 0.5
PGOOD_RISE_TIMEOUT = 2.0  # it normally rises within 50 ms
ALERT = "!!"  # run_stage() logs stage output that starts with this as a warning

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


# ----------------------------------------------------------------------------
# Complete flash images (backup, downgrade, restore)
# ----------------------------------------------------------------------------
@dataclasses.dataclass
class FlashImage:
    """The DMC flash plus one or more SPI regions, {address: bytes}. SPI region
    0 holds the descriptor table; others hold entries stored outside it."""

    dmc: bytes
    spi: dict

    def regions(self):
        """[(name, address, data)], DMC last."""
        out = [("spi", addr, data) for addr, data in sorted(self.spi.items())]
        return out + [("dmc", DMC_FLASH_BASE, self.dmc)]

    def read_spi(self, addr, size):
        for base, data in self.spi.items():
            if base <= addr and addr + size <= base + len(data):
                return data[addr - base : addr - base + size]
        return None


def word_sum(data: bytes) -> int:
    """Boot fs checksum: 32-bit sum of little-endian words."""
    if len(data) % 4:
        raise ValueError("checksummed data is not a multiple of 4 bytes")
    return sum(struct.unpack(f"<{len(data) // 4}I", data)) & 0xFFFFFFFF


def boot_fs_descriptors(spi: bytes):
    """[{off, tag, addr, size}]. Unlike BootFs.from_binary() this accepts older
    layouts and entries whose data changed after programming."""
    out = []
    for off in range(0, FD_TABLE_END, FD_SIZE):
        raw = spi[off : off + FD_SIZE]
        if len(raw) < FD_SIZE:
            break
        addr, _copy, flags = struct.unpack_from("<III", raw)
        if flags & (1 << 24):  # invalid bit, also set in erased flash
            break
        if word_sum(raw[:28]) != struct.unpack_from("<I", raw, 28)[0]:
            raise ValueError(f"bad boot fs descriptor checksum at {off:#x}")
        tag = raw[20:28].rstrip(b"\0").decode("ascii", "replace")
        out.append({"off": off, "tag": tag, "addr": addr, "size": flags & 0xFFFFFF})
    return out


def extra_extents(spi: bytes):
    """Sector-aligned (start, end) ranges of boot fs entries that lie outside
    spi. The old firmware keeps the read-only table (boardcfg) at 0xfff000."""
    ranges = []
    for d in boot_fs_descriptors(spi):
        lo = max(d["addr"] // SPI_SECTOR * SPI_SECTOR, len(spi))
        hi = -(-(d["addr"] + d["size"]) // SPI_SECTOR) * SPI_SECTOR
        if hi > SPI_FLASH_SIZE:
            raise ValueError(f"boot fs entry {d['tag']} is outside the SPI flash")
        if hi > lo:
            ranges.append((lo, hi))
    out = []
    for lo, hi in sorted(ranges):
        if out and lo <= out[-1][1]:
            out[-1] = (out[-1][0], max(hi, out[-1][1]))
        else:
            out.append((lo, hi))
    if sum(hi - lo for lo, hi in out) > MAX_EXTRA_BACKUP:
        raise ValueError("boot fs entries outside the boot fs region are too large")
    return out


def find_boardcfg(img: FlashImage):
    return next(
        (d for d in boot_fs_descriptors(img.spi[0]) if d["tag"] == "boardcfg"), None
    )


def board_table(img: FlashImage):
    """(raw read-only table, board id), or (None, None) if there is no valid one."""
    try:
        d = find_boardcfg(img)
    except ValueError:
        return None, None
    raw = img.read_spi(d["addr"], d["size"]) if d else None
    board_id = decode_board_id(raw) if raw else None
    return (raw, board_id) if board_id else (None, None)


def set_board_table(img: FlashImage, table: bytes) -> FlashImage:
    """Copy of img with table stored where its boardcfg descriptor points, and
    the size and checksums in that descriptor updated to match."""
    d = find_boardcfg(img)
    if d is None:
        raise ValueError("image has no boardcfg entry")
    if len(table) > BOARDCFG_MAX:
        raise ValueError(f"read-only table is too large ({len(table)} bytes)")
    spi = {addr: bytearray(data) for addr, data in img.spi.items()}
    fd = spi[0][d["off"] : d["off"] + FD_SIZE]
    flags = struct.unpack_from("<I", fd, 8)[0]
    struct.pack_into("<II", fd, 8, flags & ~0xFFFFFF | len(table), word_sum(table))
    struct.pack_into("<I", fd, 28, word_sum(bytes(fd[:28])))
    spi[0][d["off"] : d["off"] + FD_SIZE] = fd

    sector = d["addr"] // SPI_SECTOR * SPI_SECTOR
    if img.read_spi(sector, SPI_SECTOR) is None:
        spi[sector] = bytearray(b"\xff" * SPI_SECTOR)
    base = max(b for b in spi if b <= d["addr"])
    spi[base][d["addr"] - base : d["addr"] - base + len(table)] = table
    return FlashImage(img.dmc, {addr: bytes(data) for addr, data in spi.items()})


def save_image(dest: Path, img: FlashImage):
    dest.mkdir(parents=True, exist_ok=True)
    files = []
    for space, addr, data in img.regions():
        if space == "dmc":
            name = DMC_BIN
        else:
            name = SPI_BIN if addr == 0 else f"spi_extra_{addr:#x}.bin"
        (dest / name).write_bytes(data)
        files.append(
            {
                "file": name,
                "space": space,
                "addr": addr,
                "size": len(data),
                "sha256": hashlib.sha256(data).hexdigest(),
            }
        )
    board_id = board_table(img)[1]
    manifest = {
        "tool": f"{TOOL_NAME} {TOOL_VERSION}",
        "board_id": f"{board_id:#x}" if board_id else None,
        "files": files,
    }
    (dest / MANIFEST).write_text(json.dumps(manifest, indent=1) + "\n")


def load_image(src: Path) -> FlashImage:
    """Read what save_image() wrote, or a backup from tool version 0.1.x, which
    has no manifest."""
    if not (src / MANIFEST).exists():
        return FlashImage(
            (src / DMC_BIN).read_bytes(), {0: (src / SPI_BIN).read_bytes()}
        )
    dmc, spi = None, {}
    try:
        for f in json.loads((src / MANIFEST).read_text())["files"]:
            if Path(f["file"]).name != f["file"]:
                raise ValueError(f"bad file name {f['file']!r}")
            data = (src / f["file"]).read_bytes()
            if hashlib.sha256(data).hexdigest() != f["sha256"]:
                raise ValueError(f"{f['file']} does not match its SHA-256")
            if f["space"] == "dmc":
                dmc = data
            else:
                spi[int(f["addr"])] = data
    except (KeyError, TypeError) as e:
        raise ValueError(f"bad {MANIFEST}: {e!r}") from e
    if dmc is None or 0 not in spi:
        raise ValueError(f"{MANIFEST} does not list both flashes")
    return FlashImage(dmc, spi)


def check_image(img: FlashImage):
    """Refuse an image that cannot boot or cannot be written as whole sectors."""
    if len(img.dmc) != DMC_FLASH_SIZE:
        raise ValueError(f"DMC image is {len(img.dmc):#x}, not {DMC_FLASH_SIZE:#x}")
    if analyze_dmc(img.dmc)["blank"]:
        raise ValueError("DMC image is blank")
    end = 0
    for addr, data in sorted(img.spi.items()):
        if addr % SPI_SECTOR or len(data) % SPI_SECTOR or not data:
            raise ValueError(f"SPI region {addr:#x} is not whole sectors")
        if addr < end or addr + len(data) > SPI_FLASH_SIZE:
            raise ValueError(f"SPI region {addr:#x} overlaps or is out of range")
        end = addr + len(data)
    fds = boot_fs_descriptors(img.spi[0])
    if not fds:
        raise ValueError("SPI image has no boot fs")
    for d in fds:
        if d["tag"] != "boardcfg" and img.read_spi(d["addr"], d["size"]) is None:
            raise ValueError(f"boot fs entry {d['tag']} is missing from the image")


def load_downgrade(spi_end: int) -> FlashImage:
    """The bundled old firmware. The SPI image is padded with 0xFF to spi_end so
    that the newer boot fs is erased. It has no read-only table yet."""
    src = resource_root() / "downgrade"
    if not (src / DOWNGRADE_SPI).exists() or not (src / DOWNGRADE_DMC).exists():
        raise ValueError(
            "this build has no old firmware; rebuild after "
            "./fetch-inputs.sh --with-downgrade"
        )
    spi = (src / DOWNGRADE_SPI).read_bytes()
    # syseng's ORION-1/image.bin is hex text, not raw binary. fetch-inputs.sh
    # decodes it into vendor/, but decode here too so a hex-text image staged
    # by hand still works. A raw SPI image cannot be all hex digits.
    hex_text = b"".join(spi.split())
    if (
        hex_text
        and len(hex_text) % 2 == 0
        and all(c in b"0123456789abcdefABCDEF" for c in hex_text)
    ):
        spi = bytes.fromhex(hex_text.decode("ascii"))
    return FlashImage(
        (src / DOWNGRADE_DMC).read_bytes(), {0: spi.ljust(spi_end, b"\xff")}
    )


def finalize_image(img, current, new_table, restoring, allow_id_change=False):
    """Settle the read-only table of an image about to be written.

    current is the backup just taken (None with --skip-backup), new_table the
    table for an explicit --board-id/--pcb-id (else None). Returns
    (image, board id); raises ValueError if the board must not be written.
    """
    cur_table, cur_id = board_table(current) if current else (None, None)
    if cur_id and cur_id >> 36 != UPI:
        raise ValueError(
            f"the connected board has board id {cur_id:#x}, which is not an Orion SLT"
        )
    own_id = board_table(img)[1] if restoring else None
    if own_id:
        if new_table:
            raise ValueError(
                f"the backup has its own board id {own_id:#x}; drop --board-id/--pcb-id"
            )
        if cur_id not in (None, GENERIC_BOARD_ID, own_id) and not allow_id_change:
            raise ValueError(
                f"the backup is from board {own_id:#x} but this is board {cur_id:#x} "
                "(--allow-id-change to override)"
            )
    else:
        table = new_table or cur_table
        if not table:
            raise ValueError(
                "no valid read-only table on the board or in the image; "
                "pass --pcb-id or --board-id"
            )
        img = set_board_table(img, table)
        own_id = board_table(img)[1]
    if not own_id or own_id >> 36 != UPI:
        raise ValueError(f"board id {own_id or 0:#x} is not an Orion SLT")
    check_image(img)
    return img, own_id


def plan_write(base: int, data: bytes, sector: int, page: int = 0x100):
    """(ranges to only erase, chunks to erase and program).

    Blank pages are left erased and not programmed with 0xFF, because MCUboot
    later writes its trailers to erased flash.
    """
    erase, chunks = [], []
    for off in range(0, len(data), sector):
        sec = data[off : off + sector]
        if not sec.strip(b"\xff"):
            if erase and erase[-1][1] == base + off:
                erase[-1] = (erase[-1][0], base + off + sector)
            else:
                erase.append((base + off, base + off + sector))
            continue
        for p in range(0, len(sec), page):
            chunk = sec[p : p + page]
            if not chunk.strip(b"\xff"):
                continue
            addr = base + off + p
            if chunks and chunks[-1][0] + len(chunks[-1][1]) == addr:
                chunks[-1][1].extend(chunk)
            else:
                chunks.append((addr, bytearray(chunk)))
    return erase, chunks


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
    (workdir / "state.json").unlink(missing_ok=True)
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

    def emit(raw):
        line = raw.decode(errors="replace").rstrip()
        if line.strip():
            level = logging.WARNING if line.startswith(ALERT) else logging.INFO
            log.log(level, "[%s] %s", name, line)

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
                emit(line)
        emit(buf)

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
def open_target_session(workdir: Path, adapter_id: str, connect_mode="halt"):
    """pyocd session on the DMC with the SPI1 FLM user script loaded, so
    reads at 0x0.. go to the external SPI flash and reads at 0x0800_0000..
    go to the DMC's own internal flash. connect_mode "attach" leaves the DMC
    running."""
    scripts_dir = str(res_paths()["scripts"])
    if scripts_dir not in sys.path:
        sys.path.append(scripts_dir)
    import pyocd_utils  # vendored

    load_pack_targets()
    cfg = workdir / "bundle" / "pyocd_config_spi1.py"
    session = pyocd_utils.get_session(cfg, adapter_id, True, None)
    session.options.set("connect_mode", connect_mode)
    session.open()
    return session


# ----------------------------------------------------------------------------
# PGOOD check and recovery
#
# Resetting the DMC also resets the ASIC, and now and then PGOOD falls while the
# ASIC boots and stays low. The DMC firmware then holds the ASIC in reset, or
# waits for PGOOD forever if it starts with PGOOD low, so the card is gone until
# its power sequence is restarted through PD1.
# ----------------------------------------------------------------------------
def read_pgood(target):
    """True/False, or None while the DMC firmware has not set the pin up (it
    would read as low then)."""
    if not target.read32(RCC_IOPENR) & (1 << 2):
        return None
    if (target.read32(GPIOC + GPIO_MODER) >> (2 * PGOOD_PIN)) & 3:
        return None
    return bool(target.read32(GPIOC + GPIO_IDR) & (1 << PGOOD_PIN))


def watch_pgood(target, seconds):
    """False as soon as PGOOD has been low for 50 ms, else its last state."""
    end, low_since = time.time() + seconds, None
    while True:
        state, now = read_pgood(target), time.time()
        if state is not False:
            low_since = None
        elif low_since is None:
            low_since = now
        elif now - low_since >= 0.05:
            return False
        if now >= end and low_since is None:
            return state
        time.sleep(0.005)


def set_powerreset(target, low: bool):
    """Drive PD1 low, or put it back to its reset state (analog, not driven).
    The DMC is halted meanwhile because its firmware also changes these registers."""
    shift = 2 * POWERRESET_PIN
    target.halt()
    try:
        target.write32(RCC_IOPENR, target.read32(RCC_IOPENR) | (1 << 3))
        target.write32(GPIOD + GPIO_BSRR, 1 << (POWERRESET_PIN + 16))
        moder = target.read32(GPIOD + GPIO_MODER) & ~(3 << shift)
        target.write32(GPIOD + GPIO_MODER, moder | ((1 if low else 3) << shift))
    finally:
        target.resume()


def alert(*lines):
    print("\n".join([ALERT * 36, *(f"{ALERT} {x}" for x in lines), ALERT * 36]))


def recover_pgood(target, workdir: Path, stage: str, watch: float) -> bool:
    """Watch PGOOD, and power cycle the ASIC if it is low. True if it was power
    cycled and PGOOD is back, in which case PCIe needs a rescan. Never raises:
    the flash result matters more than this."""
    event = None
    try:
        state = watch_pgood(target, watch)
        if state is None:
            print("PGOOD not checked: the DMC firmware has not set up the pin")
        if state is not False:
            return False
        event = {"stage": stage, "time": time.time(), "cycles": 0, "ok": False}
        while event["cycles"] < PGOOD_ATTEMPTS:
            event["cycles"] += 1
            record_pgood(workdir, event)
            alert(
                "PGOOD IS LOW: the ASIC has lost power and is off PCIe.",
                f"POWER CYCLING THE ASIC through PD1 (try {event['cycles']} of {PGOOD_ATTEMPTS})",
            )
            try:
                set_powerreset(target, True)
                time.sleep(POWERRESET_LOW)
            finally:
                set_powerreset(target, False)
            end = time.time() + PGOOD_RISE_TIMEOUT
            while not read_pgood(target) and time.time() < end:
                time.sleep(0.005)
            # The ASIC boots again now, which can fail in the same way
            if watch_pgood(target, PGOOD_WATCH):
                event["ok"] = True
                record_pgood(workdir, event)
                alert("PGOOD IS BACK after the power cycle.")
                return True
        alert("PGOOD IS STILL LOW. Power-cycle the station.")
    except Exception as e:
        if event:
            alert(f"PGOOD recovery failed: {e!r}. Power-cycle the station.")
        else:
            print(f"PGOOD not checked: {e!r}")
    return False


def check_pgood(workdir: Path, adapter_id: str, stage: str) -> bool:
    """recover_pgood() for a card that is not responding, without a DMC reset."""
    try:
        session = open_target_session(workdir, adapter_id, "attach")
    except Exception as e:
        print(f"PGOOD not checked: {e!r}")
        return False
    try:
        return recover_pgood(session.board.target, workdir, stage, 0.2)
    finally:
        session.close()


def restart_dmc(target, workdir: Path, stage: str):
    """Reset the DMC, let it run, and make sure the ASIC kept its power."""
    target.reset_and_halt()
    target.resume()
    if recover_pgood(target, workdir, stage, PGOOD_WATCH):
        load_upstream(workdir)
        import pcie_utils

        try:
            print("PCIe: removing and rescanning after the power cycle")
            pcie_utils.rescan_pcie()
        except Exception as e:
            print(f"PCIe: rescan failed ({e})")


def record_pgood(workdir: Path, event: dict):
    """Add event to state.json, or update it if it is already there."""
    st = read_state(workdir)
    events = [e for e in st.get("pgood", []) if e["time"] != event["time"]]
    st["pgood"] = events + [event]
    (workdir / "state.json").write_text(json.dumps(st, indent=1))


def report_pgood(workdir: Path):
    """Last thing in the log: did this run have to power cycle the ASIC?"""
    events = read_state(workdir).get("pgood", [])
    if not events:
        return
    lines = ["PGOOD WENT LOW DURING THIS RUN, and the tool power cycled the ASIC:"]
    for e in events:
        at = datetime.datetime.fromtimestamp(e["time"]).strftime("%H:%M:%S")
        result = "PGOOD came back" if e["ok"] else "PGOOD DID NOT COME BACK"
        lines.append(
            f"  {at} {e['stage']} stage: {e['cycles']} power cycle(s), {result}"
        )
    if events[-1]["ok"]:
        lines.append("The board has power again. The flash result above still stands.")
    else:
        lines.append("THE ASIC HAS NO POWER. Power-cycle the station.")
    lines.append('See "PGOOD recovery" in README.md.')
    for line in [ALERT * 36, *(f"{ALERT} {x}" for x in lines), ALERT * 36]:
        log.warning("%s", line)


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


def dump_flashes(
    workdir: Path, a, dest: Path, spi_size: int, extras: bool = False
) -> FlashImage:
    """Halt the DMC, read SPI + DMC flash to files, then reset and resume. With
    extras, also read boot fs entries that lie beyond spi_size."""
    session = open_target_session(workdir, a.adapter_id)
    try:
        target = session.board.target
        # Halt so DMFW is not driving the shared SPI bus while the FLM reads it
        target.reset_and_halt()
        dmc = read_block(target, DMC_FLASH_BASE, DMC_FLASH_SIZE, "DMC flash")
        spi = {0: read_block(target, 0x0, spi_size, "SPI boot fs")}
        if extras:
            try:
                extents = extra_extents(spi[0])
            except ValueError as e:
                print(f"WARNING: only the boot fs region is backed up: {e}")
                extents = []
            for lo, hi in extents:
                spi[lo] = read_block(target, lo, hi - lo, f"SPI at {lo:#x}")
        img = FlashImage(dmc, spi)
        save_image(dest, img)
        restart_dmc(target, workdir, a._stage)
    finally:
        session.close()
    return img


def stage_backup(a):
    workdir = Path(a._workdir)
    tbf = _tt_boot_fs(workdir)
    exp = expected_summary(workdir / "expected" / "tt_boot_fs_recovery.hex", tbf)
    dest = workdir.parent / "backup"
    img = dump_flashes(workdir, a, dest, exp["spi_end"], extras=True)
    print(f"Backup written to {dest}")
    print(
        f"  DMC flash  : {len(img.dmc):#x} bytes, {describe_dmc(analyze_dmc(img.dmc))}"
    )
    for addr, data in sorted(img.spi.items()):
        print(f"  SPI flash  : {addr:#x}-{addr + len(data):#x}")
    board_id = board_table(img)[1]
    print(f"  board id   : {f'{board_id:#x}' if board_id else 'no valid table found'}")
    return STAGE_OK


def stage_write(a):
    """Write image/ (made by --downgrade or --restore) and compare the readback
    while the DMC is still halted, so that nothing can have changed it."""
    from pyocd.flash.eraser import FlashEraser
    from pyocd.flash.loader import FlashLoader

    workdir = Path(a._workdir)
    img = load_image(workdir.parent / "image")
    check_image(img)
    logging.getLogger("pyocd.flash.eraser").setLevel(logging.WARNING)
    session = open_target_session(workdir, a.adapter_id)
    try:
        target = session.board.target
        # Halt so DMFW is not driving the shared SPI bus while the FLM uses it
        target.reset_and_halt()
        erase, chunks = [], []
        for space, addr, data in img.regions():
            sector = DMC_SECTOR if space == "dmc" else SPI_SECTOR
            for probe in (addr, addr + len(data) - 1):
                region = target.memory_map.get_region_for_address(probe)
                actual = region.flash.get_sector_info(probe).size
                if actual != sector:
                    raise RuntimeError(f"sector size at {probe:#x} is {actual:#x}")
            e, c = plan_write(addr, data, sector)
            erase += e
            chunks += c

        mark_state(workdir, "erase_started")
        print(f"Erasing {sum(hi - lo for lo, hi in erase):#x} bytes of unused flash...")
        if erase:
            FlashEraser(session, FlashEraser.Mode.SECTOR).erase(erase)
        mark_state(workdir, "program_started")
        print(f"Programming {sum(len(d) for _, d in chunks):#x} bytes...")
        loader = FlashLoader(
            session, chip_erase="sector", smart_flash=False, keep_unwritten=False
        )
        for addr, data in chunks:
            loader.add_data(addr, list(data))
        loader.commit()
        mark_state(workdir, "program_done")

        try:
            target.reset_and_halt()
            spi = {
                addr: read_block(target, addr, len(data), f"SPI at {addr:#x}")
                for addr, data in sorted(img.spi.items())
            }
            dmc = read_block(target, DMC_FLASH_BASE, len(img.dmc), "DMC flash")
            got = FlashImage(dmc, spi)
            save_image(workdir.parent / "readback", got)
        except Exception as e:
            print(f"readback failed: {e!r}")
            return STAGE_VERIFY_READBACK_FAILED
        ok = compare_images(img, got)
        print("VERIFY RESULT:", "PASS" if ok else "FAIL")
        restart_dmc(target, workdir, a._stage)
        return STAGE_OK if ok else STAGE_VERIFY_MISMATCH
    finally:
        session.close()


def compare_images(want: FlashImage, got: FlashImage) -> bool:
    ok = True
    for (space, addr, a), (_, _, b) in zip(want.regions(), got.regions()):
        bad = sum(x != y for x, y in zip(a, b)) + abs(len(a) - len(b))
        ok = ok and not bad
        print(
            f"  {'FAIL' if bad else 'PASS'}  {space} {addr:#x}-{addr + len(a):#x}: "
            f"{f'{bad} bytes differ' if bad else 'identical'}"
        )
    return ok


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


# Seconds a listed card may stay unresponsive before stage_recover rescans it
RESCAN_AFTER = 10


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

    last_rescan = time.time()

    class _Programmer(rb.FileProgrammer):
        def program(self, *args, **kw):
            nonlocal last_rescan
            mark_state(workdir, "program_started")
            r = super().program(*args, **kw)
            mark_state(workdir, "program_done")
            last_rescan = time.time()
            return r

    # Upstream only rescans while the card is not listed. The DMFW update resets
    # the card after upstream's first rescan, which leaves it listed but not
    # responding until the next one, so ask for a rescan in that case too. If
    # upstream drops cards_on_bus, this raises here, before the erase. A rescan
    # does not help if the ASIC lost PGOOD, so check that first.
    upstream_on_bus = rb.cards_on_bus

    def cards_on_bus(board_config):
        nonlocal last_rescan
        if not upstream_on_bus(board_config):
            check_pgood(workdir, a.adapter_id, a._stage)
            last_rescan = time.time()
            return False
        if time.time() - last_rescan < RESCAN_AFTER:
            return True
        check_pgood(workdir, a.adapter_id, a._stage)
        print("Card is listed but not responding, removing and rescanning")
        last_rescan = time.time()
        return False

    rb.FlashEraser = _Eraser
    rb.FileProgrammer = _Programmer
    rb.cards_on_bus = cards_on_bus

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
        img = dump_flashes(workdir, a, dest, exp["spi_end"])
    except Exception as e:
        print(f"readback failed: {e!r}")
        return STAGE_VERIFY_READBACK_FAILED
    ok = verify_images(exp, img.dmc, img.spi[0], tbf)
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
    if a.downgrade:
        # Old firmware does not support ping_dmc / new telemetry, so only
        # remove+rescan PCIe and verify the device re-enumerates.
        while time.time() < deadline:
            try:
                check_pgood(workdir, a.adapter_id, a._stage)
                print("PCIe: removing and rescanning for old firmware")
                pcie_utils.rescan_pcie()
                time.sleep(2)
                if Path("/dev/tenstorrent/0").exists():
                    print(
                        "PCIe: card re-enumerated (ARC/DMC ping skipped for old firmware)"
                    )
                    return STAGE_OK
            except Exception as e:
                print(f"PCIe: rescan failed ({e})")
            time.sleep(3)
        print("PCIe: card did not re-enumerate in time")
        return 1

    # The verify stage resets the board, so the card can still be listed but
    # read as all 0xFF until it is removed and rescanned. Leave time between
    # rescans for the link to train.
    next_rescan = time.time() + 10
    while time.time() < deadline:
        try:
            missing = not Path("/dev/tenstorrent/0").exists()
            if missing or time.time() >= next_rescan:
                check_pgood(workdir, a.adapter_id, a._stage)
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
    "write": stage_write,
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


def load_source(a, outdir: Path, spi_end: int):
    """The image for --downgrade/--restore, before its read-only table is
    settled; None for a normal update."""
    if a.downgrade:
        img = load_downgrade(spi_end)
    elif a.restore:
        src = Path(a.restore)
        if (src / "backup").is_dir():
            src = src / "backup"
        for name in ("backup", "image", "readback"):
            if src.resolve() == (outdir / name).resolve():
                raise ValueError("--out-dir would overwrite the backup being restored")
        img = load_image(src)
        log.info("Restoring from %s", src)
    else:
        return None
    check_image(img)
    board_id = board_table(img)[1]
    if board_id and board_id >> 36 != UPI:
        raise ValueError(
            f"the image has board id {board_id:#x}, which is not an Orion SLT"
        )
    return img


def write_image(a, outdir: Path, workdir: Path, stage_args, timeouts, logfile) -> int:
    """Steps 4-6 for --downgrade/--restore. Returns the exit code."""
    rc, to = run_stage("write", stage_args, timeouts["write"], logfile)
    st = read_state(workdir)
    retry = f"--restore {outdir / 'image'}"
    if rc == STAGE_VERIFY_MISMATCH:
        log.error(
            "Verification FAILED: readback does not match the image. Retry with %s",
            retry,
        )
        return EXIT_VERIFY_MISMATCH
    if rc != STAGE_OK:
        if "program_done" in st:
            log.error(
                "Programmed, but could not read the flash back. Retry with %s", retry
            )
            return EXIT_TIMEOUT if to else EXIT_VERIFY_READBACK_FAILED
        if "erase_started" in st:
            log.error(
                "FLASH IS ONLY PARTLY WRITTEN. The board will not boot. Retry with %s "
                "(the previous contents are in %s).",
                retry,
                outdir / "backup",
            )
            return EXIT_TIMEOUT if to else EXIT_ERASED_NOT_PROGRAMMED
        log.error("Failed before the erase step; flash was NOT touched.")
        return EXIT_TIMEOUT if to else EXIT_PREFLASH_FAILED

    if not a.skip_pcie_check:
        # The old firmware has no DMFW slot and cannot answer the DMC ping. A
        # restored backup can be old firmware too, so go by the image.
        dmc = load_image(outdir / "image").dmc
        old_fw = not analyze_dmc(dmc)["dmfw_slot_header"]
        pcie_args = list(stage_args) + (["--downgrade"] if old_fw else [])
        rc, _ = run_stage("pcie", pcie_args, timeouts["pcie"], logfile)
        if rc != STAGE_OK:
            log.warning(
                "Flash verified OK, but the card did not re-enumerate cleanly on PCIe. "
                "Power-cycle the station and check with lspci -d 1e52:"
            )
    log.info(
        "SUCCESS: %s written and verified. Log: %s",
        "old firmware" if a.downgrade else "backup",
        logfile,
    )
    return EXIT_OK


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
    m = p.add_mutually_exclusive_group()
    m.add_argument(
        "--downgrade",
        action="store_true",
        help="write the bundled old firmware instead of updating; keeps the board's "
        "read-only table unless --pcb-id/--board-id is given",
    )
    m.add_argument(
        "--restore",
        metavar="DIR",
        help="write back a backup: the output folder of an earlier run, or its backup/ folder",
    )
    p.add_argument(
        "--allow-id-change",
        action="store_true",
        help="with --restore, accept a backup taken from a different board",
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

    explicit_id = bool(a.board_id or a.pcb_id)
    try:
        board_id = compute_board_id(a)
        if a.downgrade and a.skip_backup and not explicit_id:
            raise ValueError(
                "--downgrade --skip-backup needs --pcb-id or --board-id, because the "
                "board's own read-only table is taken from the backup"
            )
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
    if not (a.downgrade or a.restore):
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
        if not (a.downgrade or a.restore):
            log_expected(exp)
        log.info("pyocd target %s resolved from bundled pack", PYOCD_TARGET)
    except Exception as e:
        log.exception("Preparation failed: %s", e)
        return EXIT_PREFLASH_FAILED
    try:
        return update_board(
            a, outdir, workdir, exp, board_id, explicit_id, timeouts, logfile
        )
    finally:
        report_pgood(workdir)


def update_board(
    a, outdir: Path, workdir: Path, exp, board_id, explicit_id, timeouts, logfile
) -> int:
    """Steps 2-6 of main(). Returns the exit code."""
    try:
        source = load_source(a, outdir, exp["spi_end"])
    except (OSError, ValueError) as e:
        log.error("Cannot use this image, flash was NOT touched: %s", e)
        return EXIT_PREFLASH_FAILED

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
    stage_args = ["--_workdir", str(workdir), "--adapter-id", adapter_id]

    # 3. backup
    if not a.skip_backup:
        rc, to = run_stage("backup", stage_args, timeouts["backup"], logfile)
        if rc != STAGE_OK:
            log.error(
                "Backup failed; flash was NOT touched. Check the SWD connection "
                "(ST-Link on the DMC SWD header, board powered) and re-run."
            )
            return EXIT_TIMEOUT if to else EXIT_PREFLASH_FAILED
    if source is not None:
        try:
            image, board_id = finalize_image(
                source,
                None if a.skip_backup else load_image(outdir / "backup"),
                exp["spi"]["boardcfg"] if explicit_id else None,
                bool(a.restore),
                a.allow_id_change,
            )
            save_image(outdir / "image", image)
        except (OSError, ValueError) as e:
            log.error("Stopping, flash was NOT touched: %s", e)
            return EXIT_PREFLASH_FAILED
        log.info("Image to write: %s, board id %#x", outdir / "image", board_id)
    stage_args += ["--board-id", f"{board_id:#x}"]
    if a.dry_run:
        log.info(
            "DRY RUN complete: stopping before erase/program. Backups are in %s",
            outdir / "backup",
        )
        return EXIT_OK

    if source is not None:
        return write_image(a, outdir, workdir, stage_args, timeouts, logfile)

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
