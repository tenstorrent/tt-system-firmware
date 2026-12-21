#!/usr/bin/env python3
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
"""Offline tests for the post-flash verify logic. No hardware needed.

  python3 test_verify.py [RUN_DIR]

RUN_DIR is the output folder of a real run with the default board id; its
readback/ is then tested too. Needs the packages in requirements.txt.
"""

import contextlib
import io
import sys
import tempfile
from pathlib import Path

import orion_slt_dmc_recover as t

BASE = t.DMC_FLASH_BASE


def main():
    with tempfile.TemporaryDirectory() as tmp:
        return run(Path(tmp))


def run(tmp):
    work, exp_hex = t.prepare_workdir(tmp, 0x37100000000)
    tbf = t._tt_boot_fs(work)
    exp = t.expected_summary(exp_hex, tbf)
    ih, ent = exp["ih"], exp["spi"]["entries"]
    spi0 = ih.tobinstr(start=0, end=exp["spi_end"] - 1)
    dmc0 = ih.tobinstr(start=BASE, end=BASE + t.DMC_FLASH_SIZE - 1)

    slot, staged, size = (
        ent["dmfw"]["spi_addr"],
        ent["dmfwimg"]["spi_addr"],
        ent["dmfwimg"]["size"],
    )
    image = spi0[staged : staged + size]
    pad = slot + size  # first 0xFF pad byte
    pad_end = (pad + 0xFFF) & ~0xFFF
    magic = ent["dmfwtail"]["spi_addr"] + ent["dmfwtail"]["size"] - 16
    main_end = ent["maintail"]["spi_addr"] + ent["maintail"]["size"]

    def put(blob, *edits):
        b = bytearray(blob)
        for addr, data in edits:
            b[addr : addr + len(data)] = data
        return bytes(b)

    def flip(blob, addr):
        return put(blob, (addr, bytes([blob[addr] ^ 0x10])))

    booted = put(
        spi0,
        (slot, image + b"\xff" * (pad_end - pad)),
        (magic, b"\xff" * 16),
        (main_end - 32, b"\x01"),
        (main_end - 24, b"\x01"),
    )

    cases = [
        ("as programmed, not booted", dmc0, spi0, True),
        ("after a healthy first boot", dmc0, booted, True),
        (
            "SMC image not confirmed yet",
            dmc0,
            put(booted, (main_end - 24, b"\xff")),
            True,
        ),
    ]
    sources = [("synthetic", dmc0, booted)]
    if len(sys.argv) > 1:
        rb = Path(sys.argv[1]) / "readback"
        dmc_r, spi_r = (
            (rb / "dmc_flash_0x08000000.bin").read_bytes(),
            (rb / "spi_bootfs_0x0.bin").read_bytes(),
        )
        cases.append(("real readback", dmc_r, spi_r, True))
        sources.append(("real", dmc_r, spi_r))
    dslot = t.DMC_DMFW_SLOT - BASE
    for src, d, s in sources:
        for name, addr in [
            ("installed copy, first byte", slot),
            ("installed copy, middle", slot + size // 2),
            ("installed copy, last byte", pad - 1),
            ("padding after copy", pad),
            ("staged image leftover", pad_end),
            ("DMFW trailer magic", magic),
            ("SMC copy_done", main_end - 32),
            ("SMC image_ok", main_end - 24),
            ("SMC trailer magic", main_end - 16),
            ("descriptor table", 0x10),
            ("boardcfg", ent["boardcfg"]["spi_addr"]),
            ("cmfw", ent["cmfw"]["spi_addr"] + 100)
            if "cmfw" in ent
            else ("first image", 0x14000 + 100),
        ]:
            cases.append((f"{src}: corrupt {name}", d, flip(s, addr), False))
        cases += [
            (f"{src}: corrupt DMC MCUboot", flip(d, 0x100), s, False),
            (f"{src}: corrupt DMC DMFW", flip(d, dslot + size // 2), s, False),
            (
                f"{src}: copy present, trailer not erased",
                d,
                put(s, (magic, t.MCUBOOT_TRAILER_MAGIC)),
                False,
            ),
            (
                f"{src}: trailer erased, no copy",
                d,
                put(spi0, (magic, b"\xff" * 16)),
                False,
            ),
            (f"{src}: short SPI readback", d, s[:-0x1000], False),
            (f"{src}: blank SPI", d, b"\xff" * len(s), False),
            (f"{src}: blank DMC", b"\xff" * len(d), s, False),
        ]
    failures = 0
    for name, d, s, want in cases:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            got = t.verify_images(exp, d, s, tbf)
        good = got == want
        failures += not good
        print(
            f"{'ok  ' if good else 'FAIL'} {name}: verify {'PASS' if got else 'FAIL'}"
        )
        if not good:
            print(out.getvalue())
    print(f"{len(cases) - failures}/{len(cases)} as expected")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
