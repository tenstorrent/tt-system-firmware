#!/usr/bin/env python3
# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0
"""Offline tests for --downgrade and --restore. No hardware needed: the probe
is never opened, and flash is simulated in memory.

  python3 test_write_image.py

Needs the packages in requirements.txt and a vendor/ that includes the old
firmware (fetch-inputs.sh --with-downgrade or --downgrade-from).
"""

import contextlib
import io
import shutil
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

import orion_slt_dmc_recover as t

SERIAL = 0x37100001234
OTHER = 0x37100005678
P150A = 0x40100001234
OLD_RO_ADDR = 0xFFF000


class FakeFlash:
    """NOR flash: erase sets bits, programming only clears them."""

    def __init__(self, img, fail_after=None, corrupt=None):
        self.spi = bytearray(b"\xa5" * 0x1000000)  # stale data everywhere
        self.dmc = bytearray(img.dmc)
        for addr, data in img.spi.items():
            self.spi[addr : addr + len(data)] = data
        self.fail_after, self.corrupt = fail_after, corrupt
        self.halted = False
        self.booted = 0
        self.regs = {}
        self.pgood_falls = 0  # number of coming ASIC boots that lose PGOOD
        self.power_cycles = 0
        self.boot_asic()
        self.board = types.SimpleNamespace(target=self)
        self.memory_map = self

    def close(self):
        pass

    def reset_and_halt(self):
        self.halted = True
        self.in_reset = True
        self.regs = {}  # GPIO clocks off

    def halt(self):
        self.halted = True

    def resume(self):
        self.halted = False
        if self.in_reset:
            self.booted += 1
            self.boot_asic()

    # -- DMC firmware, PGOOD (PC14) and the power reset (PD1) ----------------
    def boot_asic(self):
        self.in_reset = False
        self.regs = {
            t.RCC_IOPENR: 0xF,
            t.GPIOC: 0x43FF7FFF,
            t.GPIOD: 0xFFFFFF5F,
        }
        self.pgood = self.pgood_falls <= 0
        self.pgood_falls -= 1

    def read32(self, addr):
        if addr == t.GPIOC + t.GPIO_IDR:
            return self.pgood << t.PGOOD_PIN
        return self.regs.get(addr, 0)

    def write32(self, addr, value):
        assert self.halted
        before = self.regs.get(addr, 0)
        self.regs[addr] = value
        if addr == t.GPIOD:
            assert (value ^ before) & ~0xC == 0  # other pins are left alone
            if value & 0xC == 0x4:
                assert self.regs[t.GPIOD + t.GPIO_BSRR] == 1 << 17
                self.pgood = False
            elif before & 0xC == 0x4:
                self.power_cycles += 1
                self.boot_asic()

    def get_region_for_address(self, addr):
        size = t.DMC_SECTOR if addr >= t.DMC_FLASH_BASE else t.SPI_SECTOR
        info = types.SimpleNamespace(size=size)
        return types.SimpleNamespace(
            flash=types.SimpleNamespace(get_sector_info=lambda _: info)
        )

    def _mem(self, addr):
        if addr >= t.DMC_FLASH_BASE:
            return self.dmc, addr - t.DMC_FLASH_BASE, t.DMC_SECTOR
        return self.spi, addr, t.SPI_SECTOR

    def read_memory_block8(self, addr, size):
        assert self.halted
        mem, off, _ = self._mem(addr)
        return list(mem[off : off + size])

    def erase(self, lo, hi):
        assert self.halted
        mem, off, sector = self._mem(lo)
        assert off % sector == 0 and (hi - lo) % sector == 0
        mem[off : off + hi - lo] = b"\xff" * (hi - lo)

    def program(self, chunks):
        sectors = set()
        for addr, data in chunks:
            _, off, sector = self._mem(addr)
            first = addr - off % sector
            sectors |= {(a, a + sector) for a in range(first, addr + len(data), sector)}
        for lo, hi in sectors:
            self.erase(lo, hi)
        for n, (addr, data) in enumerate(chunks):
            if n == self.fail_after:
                raise RuntimeError("simulated SWD failure")
            mem, off, _ = self._mem(addr)
            for i, b in enumerate(data):
                mem[off + i] &= b
        if self.corrupt is not None:
            self.spi[self.corrupt] ^= 1


class FakeEraser:
    Mode = types.SimpleNamespace(SECTOR=3)

    def __init__(self, session, mode):
        assert mode == self.Mode.SECTOR
        self.flash = session

    def erase(self, ranges):
        for lo, hi in ranges:
            self.flash.erase(lo, hi)


class FakeLoader:
    def __init__(self, session, chip_erase, smart_flash, keep_unwritten):
        assert (chip_erase, smart_flash, keep_unwritten) == ("sector", False, False)
        self.flash, self.chunks = session, []

    def add_data(self, addr, data):
        self.chunks.append((addr, data))

    def commit(self):
        self.flash.program(self.chunks)


class WriteImage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = Path(tempfile.mkdtemp())
        cls.addClassCleanup(shutil.rmtree, cls.root)
        with contextlib.redirect_stdout(io.StringIO()):
            work, exp_hex = t.prepare_workdir(cls.root / "prep", SERIAL)
            cls.exp = t.expected_summary(exp_hex, t._tt_boot_fs(work))
        ih, cls.end = cls.exp["ih"], cls.exp["spi_end"]
        cls.table = cls.exp["spi"]["boardcfg"]
        # A board running the current release, and one running the old firmware
        cls.new = t.FlashImage(
            ih.tobinstr(
                start=t.DMC_FLASH_BASE, end=t.DMC_FLASH_BASE + t.DMC_FLASH_SIZE - 1
            ),
            {0: ih.tobinstr(start=0, end=cls.end - 1)},
        )
        cls.old = t.set_board_table(t.load_downgrade(cls.end), cls.table)

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(dir=self.root))
        self.rescan = mock.Mock()

    def table_for(self, board_id):
        import read_only_pb2

        raw = read_only_pb2.ReadOnly(
            board_id=board_id, vendor_id=0x1E52
        ).SerializeToString()
        return raw + bytes(range(-len(raw) % 4))

    def with_id(self, img, board_id):
        return t.set_board_table(img, self.table_for(board_id))

    def run_tool(self, flash, *args):
        """main() with the probe replaced by flash. Returns (exit code, out dir)."""
        out = Path(tempfile.mkdtemp(dir=self.tmp)) / "run"

        def run_stage(name, stage_args, timeout, logfile):
            self.assertNotEqual(name, "recover")
            if name == "pcie":
                self.pcie_args = stage_args
                return t.STAGE_OK, False
            a = t.build_parser().parse_args(["--_stage", name] + stage_args)
            return t.run_child_stage(a), False

        with (
            mock.patch.object(t, "run_stage", run_stage),
            mock.patch.object(t, "list_probes", side_effect=AssertionError),
            mock.patch.object(t, "select_probe", lambda _: ("FAKE", t.EXIT_OK)),
            mock.patch.object(t, "open_target_session", lambda *_: flash),
            mock.patch.object(t, "setup_logging", lambda o, _: self.mklog(o)),
            mock.patch.object(t, "PGOOD_WATCH", 0.02),
            mock.patch.object(t, "POWERRESET_LOW", 0),
            mock.patch.object(t, "PGOOD_RISE_TIMEOUT", 0.02),
            mock.patch("pcie_utils.rescan_pcie", self.rescan),
            mock.patch("pyocd.flash.eraser.FlashEraser", FakeEraser),
            mock.patch("pyocd.flash.loader.FlashLoader", FakeLoader),
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()),
        ):
            rc = t.main(["--no-root-check", "--out-dir", str(out), *map(str, args)])
        return rc, out

    @staticmethod
    def mklog(out):
        out.mkdir(parents=True, exist_ok=True)
        return out / "log"

    def assert_flash(self, flash, img):
        self.assertEqual(bytes(flash.dmc), img.dmc)
        for addr, data in img.spi.items():
            self.assertEqual(bytes(flash.spi[addr : addr + len(data)]), data)

    # -- old firmware image --------------------------------------------------
    def test_old_image_layout(self):
        raw = t.load_downgrade(self.end)
        self.assertEqual(t.board_table(raw), (None, None))
        self.assertEqual(t.extra_extents(raw.spi[0]), [(OLD_RO_ADDR, 0x1000000)])
        for d in t.boot_fs_descriptors(raw.spi[0]):
            if d["tag"] != "boardcfg":
                self.assertIsNotNone(raw.read_spi(d["addr"], d["size"]), d["tag"])

    def test_only_the_table_and_its_descriptor_change(self):
        raw = t.load_downgrade(self.end)
        fd = t.find_boardcfg(raw)["off"]
        self.assertEqual(self.old.dmc, raw.dmc)
        self.assertEqual(self.old.spi[0][:fd], raw.spi[0][:fd])
        self.assertEqual(self.old.spi[0][fd + 32 :], raw.spi[0][fd + 32 :])
        self.assertEqual(self.old.read_spi(OLD_RO_ADDR, len(self.table)), self.table)
        self.assertEqual(t.board_table(self.old), (self.table, SERIAL))

    # -- downgrade -----------------------------------------------------------
    def test_downgrade_keeps_board_table(self):
        flash = FakeFlash(self.new)
        rc, out = self.run_tool(flash, "--downgrade")
        self.assertEqual(rc, t.EXIT_OK)
        self.assert_flash(flash, self.old)
        self.assertFalse(flash.halted)
        self.assertEqual(t.load_image(out / "backup"), self.new)

    def test_downgrade_blank_board_needs_an_id(self):
        blank = t.FlashImage(b"\xff" * t.DMC_FLASH_SIZE, {0: b"\xff" * self.end})
        flash = FakeFlash(blank)
        self.assertEqual(self.run_tool(flash, "--downgrade")[0], t.EXIT_PREFLASH_FAILED)
        self.assert_flash(flash, blank)
        rc, _ = self.run_tool(flash, "--downgrade", "--pcb-id", "1234")
        self.assertEqual(rc, t.EXIT_OK)
        self.assert_flash(flash, self.old)

    def test_downgrade_refuses_other_board_types(self):
        board = self.with_id(self.new, P150A)
        flash = FakeFlash(board)
        for extra in ([], ["--pcb-id", "1234"]):
            rc, _ = self.run_tool(flash, "--downgrade", *extra)
            self.assertEqual(rc, t.EXIT_PREFLASH_FAILED)
            self.assert_flash(flash, board)

    def test_downgrade_without_backup_needs_an_id(self):
        flash = FakeFlash(self.new)
        rc, _ = self.run_tool(flash, "--downgrade", "--skip-backup")
        self.assertEqual(rc, t.EXIT_USAGE)
        self.assert_flash(flash, self.new)

    def test_dry_run_writes_nothing(self):
        flash = FakeFlash(self.new)
        rc, out = self.run_tool(flash, "--downgrade", "--dry-run")
        self.assertEqual(rc, t.EXIT_OK)
        self.assert_flash(flash, self.new)
        self.assertEqual(t.load_image(out / "image"), self.old)

    # -- restore -------------------------------------------------------------
    def test_round_trip(self):
        flash = FakeFlash(self.new)
        _, first = self.run_tool(flash, "--downgrade")
        rc, _ = self.run_tool(flash, "--restore", first)
        self.assertEqual(rc, t.EXIT_OK)
        self.assert_flash(flash, self.new)
        self.assertEqual(self.pcie_args[-1], f"{SERIAL:#x}")

    def test_old_board_backup_includes_its_table(self):
        flash = FakeFlash(self.old)
        _, out = self.run_tool(flash, "--downgrade", "--dry-run")
        self.assertEqual(t.load_image(out / "backup"), self.old)
        # A normal update chip-erases the SPI flash and writes the generic id
        flash.spi[:] = b"\xff" * len(flash.spi)
        flash.spi[: self.end] = self.with_id(self.new, t.GENERIC_BOARD_ID).spi[0]
        rc, _ = self.run_tool(flash, "--restore", out / "backup")
        self.assertEqual(rc, t.EXIT_OK)
        self.assert_flash(flash, self.old)

    def test_restore_0_1_backup_without_manifest(self):
        t.save_image(self.tmp / "b", self.new)
        (self.tmp / "b" / t.MANIFEST).unlink()
        flash = FakeFlash(self.old)
        self.assertEqual(self.run_tool(flash, "--restore", self.tmp / "b")[0], 0)
        self.assert_flash(flash, self.new)

    def test_restore_refusals(self):
        good = self.tmp / "good"
        t.save_image(good, self.new)
        t.save_image(self.tmp / "p150a", self.with_id(self.new, P150A))
        t.save_image(
            self.tmp / "blank",
            t.FlashImage(b"\xff" * t.DMC_FLASH_SIZE, {0: b"\xff" * self.end}),
        )
        shutil.copytree(good, self.tmp / "damaged")
        with open(self.tmp / "damaged" / t.SPI_BIN, "r+b") as f:
            f.seek(0x20000)
            f.write(b"\0")
        shutil.copytree(good, self.tmp / "truncated")
        (self.tmp / "truncated" / t.MANIFEST).unlink()
        with open(self.tmp / "truncated" / t.SPI_BIN, "r+b") as f:
            f.truncate(0x100000)
        flash = FakeFlash(self.old)
        for name in ("p150a", "blank", "damaged", "truncated", "missing"):
            with self.subTest(name):
                rc, _ = self.run_tool(flash, "--restore", self.tmp / name)
                self.assertEqual(rc, t.EXIT_PREFLASH_FAILED)
                self.assert_flash(flash, self.old)
        with self.subTest("explicit id"):
            rc, _ = self.run_tool(flash, "--restore", good, "--pcb-id", "1")
            self.assertEqual(rc, t.EXIT_PREFLASH_FAILED)
            self.assert_flash(flash, self.old)

    def test_restore_from_another_board(self):
        t.save_image(self.tmp / "b", self.new)
        other = self.with_id(self.new, OTHER)
        flash = FakeFlash(other)
        rc, _ = self.run_tool(flash, "--restore", self.tmp / "b")
        self.assertEqual(rc, t.EXIT_PREFLASH_FAILED)
        self.assert_flash(flash, other)
        rc, _ = self.run_tool(flash, "--restore", self.tmp / "b", "--allow-id-change")
        self.assertEqual(rc, t.EXIT_OK)
        self.assert_flash(flash, self.new)

    def test_out_dir_must_not_overwrite_the_backup(self):
        run = self.tmp / "run"
        t.save_image(run / "backup", self.new)
        a = t.build_parser().parse_args(["--restore", str(run)])
        with self.assertRaisesRegex(ValueError, "overwrite"):
            t.load_source(a, run, self.end)

    # -- PGOOD ---------------------------------------------------------------
    def test_pgood_ok_is_left_alone(self):
        flash = FakeFlash(self.new)
        with self.assertLogs(t.log, "INFO") as logs:
            rc, out = self.run_tool(flash, "--downgrade", "--dry-run")
        self.assertNotIn("PGOOD", "\n".join(logs.output))
        self.assertEqual((rc, flash.power_cycles), (t.EXIT_OK, 0))
        self.assertNotIn("pgood", t.read_state(out / "work"))
        self.rescan.assert_not_called()

    def test_pgood_is_recovered_and_reported(self):
        for falls in (1, 2):
            with self.subTest(falls=falls):
                self.rescan.reset_mock()
                flash = FakeFlash(self.new)
                flash.pgood_falls = falls
                with self.assertLogs(t.log, "WARNING") as logs:
                    rc, _ = self.run_tool(flash, "--downgrade", "--dry-run")
                self.assertEqual((rc, flash.power_cycles), (t.EXIT_OK, falls))
                self.assertTrue(flash.pgood)
                self.assertEqual(flash.regs[t.GPIOD], 0xFFFFFF5F)  # PD1 released
                self.rescan.assert_called_once()
                text = "\n".join(logs.output)
                self.assertIn("PGOOD WENT LOW DURING THIS RUN", text)
                self.assertIn(f"{falls} power cycle(s), PGOOD came back", text)

    def test_pgood_that_stays_low_is_reported(self):
        flash = FakeFlash(self.new)
        flash.pgood_falls = 99
        with self.assertLogs(t.log, "WARNING") as logs:
            rc, _ = self.run_tool(flash, "--downgrade")
        self.assertEqual(rc, t.EXIT_OK)  # the flash is still written and verified
        self.assert_flash(flash, self.old)
        self.assertEqual(flash.power_cycles, 2 * t.PGOOD_ATTEMPTS)
        self.assertIn("THE ASIC HAS NO POWER", "\n".join(logs.output))

    def test_pgood_pin_that_is_not_set_up_is_not_low(self):
        flash = FakeFlash(self.new)
        flash.pgood = False
        flash.regs[t.GPIOC] = 0xFFFFFFFF  # analog, as after a reset
        self.assertIsNone(t.watch_pgood(flash, 0.06))
        flash.regs = {}  # GPIO clocks off
        self.assertIsNone(t.watch_pgood(flash, 0.06))

    # -- failures ------------------------------------------------------------
    def test_interrupted_write_can_be_finished(self):
        flash = FakeFlash(self.new, fail_after=3)
        rc, out = self.run_tool(flash, "--downgrade")
        self.assertEqual(rc, t.EXIT_ERASED_NOT_PROGRAMMED)
        self.assertEqual(flash.booted, 1)  # after the backup only
        flash.fail_after = None
        rc, _ = self.run_tool(flash, "--restore", out / "image")
        self.assertEqual(rc, t.EXIT_OK)
        self.assert_flash(flash, self.old)

    def test_bad_readback_is_reported(self):
        for addr in (0x15010, 0x200000, OLD_RO_ADDR):
            with self.subTest(hex(addr)):
                flash = FakeFlash(self.new, corrupt=addr)
                rc, _ = self.run_tool(flash, "--downgrade")
                self.assertEqual(rc, t.EXIT_VERIFY_MISMATCH)

    def test_blank_pages_are_not_programmed(self):
        for space, addr, data in self.old.regions() + self.new.regions():
            sector = t.DMC_SECTOR if space == "dmc" else t.SPI_SECTOR
            _, chunks = t.plan_write(addr, data, sector)
            for _, chunk in chunks:
                for i in range(0, len(chunk), 0x100):
                    self.assertTrue(chunk[i : i + 0x100].strip(b"\xff"))


if __name__ == "__main__":
    unittest.main()
