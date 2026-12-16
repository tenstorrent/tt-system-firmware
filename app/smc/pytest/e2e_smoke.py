#!/bin/env python3

# Copyright (c) 2024 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

import logging
import os
import subprocess
import re
import sys
import time
from pathlib import Path
from urllib.request import urlretrieve

import pyluwen
import pytest
import get_ttzp_version


def strip_ansi_codes(s):
    ansi_escape = re.compile(r"\x1B\[[0-?]*[ -/]*[@-~]")
    return ansi_escape.sub("", s)


try:
    from twister_harness import DeviceAdapter
    from twister_harness.exceptions import (
        TwisterHarnessException,
        TwisterHarnessTimeoutException,
    )
except ImportError:
    # Fallback if twister_harness is not available
    print("Warning: twister_harness module not found. Using fallback harness")

    class TwisterHarnessException(Exception):
        pass

    class TwisterHarnessTimeoutException(Exception):
        pass

    class DeviceConfig:
        def __init__(self, fwbundle=None):
            self.app_build_dir = Path(fwbundle).parent / "smc"

    class DeviceAdapter:
        def __init__(self, fwbundle=None):
            self.fwbundle = fwbundle
            self.device_config = DeviceConfig(fwbundle)

        def launch(self):
            result = subprocess.run(
                ["tt-flash", str(self.fwbundle), "--force"],
                capture_output=True,
                text=True,
            )

            assert "FLASH SUCCESS" in strip_ansi_codes(result.stdout)


TTZP = Path(__file__).parents[3]
sys.path.append(str(TTZP / "scripts"))
from pcie_utils import rescan_pcie  # noqa: E402
import smc_test_recovery  # noqa: E402
import gddr_mrisc_layout  # noqa: E402
import dmc_reset  # noqa: E402

logger = logging.getLogger(__name__)

SCRIPT_DIR = Path(os.path.dirname(os.path.abspath(__file__)))


def _skip_boards(board_name) -> bool:
    return board_name in ("loudbox", "quietbox2") or "galaxy" in board_name.lower()


REFCLK_HZ = 50_000_000

# Constant memory addresses we can read from SMC
ARC_STATUS = 0x80030060
ARC_MISC_CTRL = 0x80030100
BOOT_STATUS = 0x80030408
ERROR_STATUS0 = 0x80030410
PCIE_INIT_CPL_TIME_REG_ADDR = 0x80030438
CMFW_START_TIME_REG_ADDR = 0x8003043C
ARC_START_TIME_REG_ADDR = 0x80030440
ARC_HANG_PC_REG_ADDR = 0x80030454
TELEMETRY_DATA_REG_ADDR = 0x80030430

# Blackhole reset-unit banks (active-low: 1 = deasserted / out of reset)
# Matches DeassertTileResets / DeassertRiscvResets in lib/tenstorrent/bh_arc/reset.c
RESET_UNIT_GLOBAL_RESET_ADDR = 0x80030000
RESET_UNIT_ETH_RESET_ADDR = 0x80030008
RESET_UNIT_DDR_RESET_ADDR = 0x80030010
RESET_UNIT_L2CPU_RESET_ADDR = 0x80030014
RESET_UNIT_TENSIX_RESET_BASE = 0x80030020
RESET_UNIT_TENSIX_RISC_RESET_BASE = 0x80030040
NUM_TENSIX_RESET_BANKS = 8

# Expected post-init values (normal bringup; RISC halves released)
TT_BH_GLOBAL_RESET_POST_INIT = 0x2383  # system, NOC, refclk_cnt_en, PCIe0/1, PTP
TT_BH_ETH_TILE_MASK = 0x00003FFF  # bits [13:0]
TT_BH_ETH_RISC_MASK = 0x3FFF0000  # bits [29:16]
TT_BH_ETH_RESET_POST_INIT = TT_BH_ETH_TILE_MASK | TT_BH_ETH_RISC_MASK
TT_BH_DDR_TILE_MASK = 0x000000FF  # bits [7:0]
TT_BH_DDR_RISC_MASK = 0xFFFFFF00  # bits [31:8]
TT_BH_DDR_RESET_POST_INIT = TT_BH_DDR_TILE_MASK | TT_BH_DDR_RISC_MASK
TT_BH_L2CPU_TILE_MASK = 0x0000000F  # bits [3:0]; RISC [7:4] stay asserted (BH-25/28)
TT_BH_ALL_LINES_DEASSERTED = 0xFFFFFFFF

# Functional efuse MMIO mapping (32-bit words)
EFUSE_DFT0_MEM_BASE_ADDR = 0x80040000
EFUSE_BOX_ADDR_ALIGN = 0x2000
EFUSE_BOX_FUNC = 2

FUSE_ASIC_ID_LOW_START_BIT = 1600
FUSE_ASIC_ID_HIGH_START_BIT = 5568
FUSE_ASIC_ID_OLD_START_BIT = 1056
FUSE_ASIC_ID_OLD_END_BIT = 1071
FUSE_ATE_TENSIX_ROW0_TEST_STATUS_START_BIT = 3168
FUSE_ATE_TENSIX_ROW_STRIDE = 32
NUM_TENSIX_ROWS = 10
FUSE_SLT_ATE_SLT_STATUS_START_BIT = 4160
FUSE_SLT_ATE_SLT_STATUS_END_BIT = 4161
FUSE_SLT_FUSE_MAP_VERSION_START_BIT = 4162
FUSE_SLT_FUSE_MAP_VERSION_END_BIT = 4191
FUSE_SLT_HARVESTED_TENSIX_COLUMNS_START_BIT = 5536
FUSE_SLT_HARVESTED_TENSIX_COLUMNS_END_BIT = 5551
FUSE_ATE_DDR_TEST_STATUS_START_BIT = 3504
FUSE_ATE_DDR_TEST_STATUS_END_BIT = 3511
FUSE_SLT_DDR_TEST_STATUS_16G_START_BIT = 5472
FUSE_SLT_DDR_TEST_STATUS_16G_END_BIT = 5479
FUSE_SLT_DDR_TEST_STATUS_14G_START_BIT = 5480
FUSE_SLT_DDR_TEST_STATUS_14G_END_BIT = 5487
FUSE_SLT_DDR_TEST_STATUS_12G_START_BIT = 5488
FUSE_SLT_DDR_TEST_STATUS_12G_END_BIT = 5495
FUSE_ATE_ETH_CTRL_TEST_STATUS_START_BIT = 3536
FUSE_ATE_ETH_CTRL_TEST_STATUS_END_BIT = 3551
FUSE_SLT_ETH_CTRL_TEST_STATUS_START_BIT = 5520
FUSE_SLT_ETH_CTRL_TEST_STATUS_END_BIT = 5535
FUSE_ATE_RISCV_L2_TEST_STATUS_START_BIT = 3520
FUSE_ATE_RISCV_L2_TEST_STATUS_END_BIT = 3535
NUM_L2CPU_CLUSTERS = 4

# ETH tile registers
# Using this as a scratch register to verify ETH tile reset
TRISC0_RESET_PC_ADDR = 0xFFB12228

# ARC messages
TT_SMC_MSG_REINIT_TENSIX = 0x20
TT_SMC_MSG_FORCE_AICLK = 0x33
TT_SMC_MSG_GET_AICLK = 0x34
TT_SMC_MSG_TEST = 0x90
TT_SMC_MSG_TOGGLE_TENSIX_RESET = 0xAF
TT_SMC_MSG_TOGGLE_SINGLE_TENSIX_RESET = 0xAE
TT_SMC_MSG_PING_DM = 0xC0
TT_SMC_MSG_SET_WDT = 0xC1
TT_SMC_MSG_READ_TS = 0x1B
TT_SMC_MSG_READ_PD = 0x1C
TT_SMC_MSG_READ_VM = 0x1D
TT_SMC_MSG_SET_VCORE_POWER_LIMIT = 0x22
TT_SMC_MSG_SET_ASIC_HOST_FMAX = 0x23
TT_SMC_MSG_CHARACTERISATION = 0xC6
TT_SMC_MSG_COUNTER = 0x35
TT_SMC_MSG_NOC_TRANSACTION = 0x25
TT_SMC_MSG_TOGGLE_GDDR_RESET = 0xB6
TT_SMC_MSG_TOGGLE_ETH_RESET = 0xB0
TT_SMC_MSG_TEST_CMD = 0x91

# Test submessage IDs (TT_SMC_MSG_TEST_CMD)
TT_SUB_MSG_TEST_EVENT_RECORD = 0x1

# Device event ring (lib/tenstorrent/bh_arc/device_events.h)
EVENT_RING_MAGIC = 0x54455652  # "TEVR"
EVENT_RING_VERSION = 1
EVENT_RING_HEADER_SIZE = 32
EVENT_RING_ENTRY_SIZE = 32
EVENT_RING_NUM_ENTRIES = 64
EVENT_RING_WPTR = 16
EVENT_RING_RPTR = 20
EVENT_RING_OVERFLOW = 24
EVENT_RING_TEST_MAX_REPEAT = 1024
EVENT_TYPE_TEST = 0x0000
EVENT_TYPE_EVENTS_SUPPRESSED = 0x0001

# Message status codes (Zephyr errno values)
MSG_STATUS_EINVAL = 22

# ETH toggle reset (eth_tile_reset_rqst) — response[1] uses eth_reset_err from ARC
ETH_RESET_ERR_INVALID_MASK = 1

# Characterization submessage IDs
TT_SUB_MSG_SET_HOST_REQUESTED_FMIN = 0x1
TT_SUB_MSG_SET_KERNEL_THROTTLER_ENABLED = 0x2
TT_SUB_MSG_SET_KERNEL_THROTTLER_STOP_NOPS_FREQ = 0x3

# Telemetry tags
TAG_VCORE_POWER = 7
TAG_DM_APP_FW_VERSION = 26
TAG_ETH_LIVE_STATUS = 21
TAG_CM_FW_VERSION = 29
TAG_ENABLED_TENSIX_COL = 34
TAG_ENABLED_ETH = 35
TAG_ENABLED_GDDR = 36
TAG_ENABLED_L2CPU = 37
TAG_INPUT_POWER = 54
TAG_ASIC_ID_HIGH = 61
TAG_ASIC_ID_LOW = 62
TAG_HOST_AICLK_LIMIT = 70
TAG_KERNEL_THROTTLER = 75
TAG_EVENT_RING_ADDR = 86
TAG_EFUSE_HARVESTED_TENSIX_COL = 95
TAG_EFUSE_HARVESTED_GDDR = 96
TAG_EFUSE_HARVESTED_ETH = 97
TAG_EFUSE_HARVESTED_L2CPU = 98

NUM_PD = 16
NUM_VM = 8
NUM_TS = 8

NUM_ETH = 14


def read_telem(arc_chip, telem_idx):
    table_addr = arc_chip.axi_read32(TELEMETRY_DATA_REG_ADDR)
    telem = arc_chip.axi_read32(table_addr + telem_idx * 4)

    return telem


def read_functional_efuse_word(arc_chip, word_idx):
    func_base = EFUSE_DFT0_MEM_BASE_ADDR + EFUSE_BOX_FUNC * EFUSE_BOX_ADDR_ALIGN
    return arc_chip.axi_read32(func_base + word_idx * 4)


def read_functional_efuse_field(arc_chip, start_bit, end_bit):
    """Reads an efuse field of up to 32 bits that may span two words"""
    word_idx = start_bit // 32
    data = read_functional_efuse_word(arc_chip, word_idx) | (
        read_functional_efuse_word(arc_chip, word_idx + 1) << 32
    )
    return (data >> (start_bit % 32)) & ((1 << (end_bit - start_bit + 1)) - 1)


def harvest_fuses_valid(arc_chip):
    """Firmware ignores harvesting fuses on parts fused before the ASIC ID moved"""
    return (
        read_functional_efuse_field(
            arc_chip, FUSE_ASIC_ID_OLD_START_BIT, FUSE_ASIC_ID_OLD_END_BIT
        )
        == 0
    )


def slt_fuse_map_version(arc_chip):
    """Returns the SLT fuse map version, or 0 if the SLT fuses are invalid"""
    slt_status = read_functional_efuse_field(
        arc_chip, FUSE_SLT_ATE_SLT_STATUS_START_BIT, FUSE_SLT_ATE_SLT_STATUS_END_BIT
    )
    if not slt_status & 0x2:
        return 0
    return read_functional_efuse_field(
        arc_chip,
        FUSE_SLT_FUSE_MAP_VERSION_START_BIT,
        FUSE_SLT_FUSE_MAP_VERSION_END_BIT,
    )


def convert_telemetry_to_float(value):
    INT32_MIN = -2147483648

    if value == INT32_MIN:
        return sys.float_info.max
    else:
        return value / 65536.0


def _verify_running_versions(board_name=None, asic_id=0):
    time.sleep(0.5)
    arc_chip = pyluwen.detect_chips()[asic_id]

    if board_name and not _skip_boards(board_name):
        expected_dmfw = get_ttzp_version.get_ttzp_version_u32(TTZP / "app/dmc/VERSION")
        actual_dmfw = read_telem(arc_chip, TAG_DM_APP_FW_VERSION)
        logger.info(
            "DMFW version expected=0x%08X actual=0x%08X",
            expected_dmfw,
            actual_dmfw,
        )
        assert expected_dmfw == actual_dmfw

    expected_smcfw = get_ttzp_version.get_ttzp_version_u32(TTZP / "app/smc/VERSION")
    actual_smcfw = read_telem(arc_chip, TAG_CM_FW_VERSION)
    logger.info(
        "SMCFW version expected=0x%08X actual=0x%08X",
        expected_smcfw,
        actual_smcfw,
    )
    assert expected_smcfw == actual_smcfw
    del arc_chip


def _expected_chip_count(board_name):
    """Number of BH chips that must enumerate before tt-flash, or None if unknown."""
    if board_name is None:
        return None
    board_name = board_name.lower()
    if "galaxy" in board_name:
        return 32
    if "loudbox" in board_name:
        return 8
    if "quietbox2" in board_name:
        return 4
    if "p300" in board_name:
        return 2
    return 1


def _prepare_and_launch_dut(
    unlaunched_dut: DeviceAdapter,
    flash_mcuboot_bl2=False,
    board_name=None,
    asic_id=0,
    timeout=20,
    skip_flash=False,
):
    """
    Optionally flash mcuboot-bl2 before launching so DMC does not remain
    on an older firmware signing path.

    When skip_flash is True, do not program the card; wait for the already
    running firmware and check versions.
    """
    min_chips = _expected_chip_count(board_name)

    if skip_flash:
        logger.info("Skipping DUT flash (--skip-flash)")
        wait_arc_boot(asic_id, timeout=timeout, min_chips=min_chips)
        _verify_running_versions(board_name=board_name, asic_id=asic_id)
        return

    should_flash_mcuboot_bl2 = flash_mcuboot_bl2 and (
        board_name is None or not _skip_boards(board_name)
    )

    if flash_mcuboot_bl2 and board_name is not None and _skip_boards(board_name):
        logger.info("Skipping mcuboot-bl2 flash on board '%s'", board_name)

    if should_flash_mcuboot_bl2:
        try:
            subprocess.check_call(
                [
                    "west",
                    "flash",
                    "--no-rebuild",
                    "-d",
                    str(
                        unlaunched_dut.device_config.app_build_dir.parent
                        / "mcuboot-bl2"
                    ),
                ]
            )
        except subprocess.CalledProcessError as e:
            pytest.exit(f"Failed to flash mcuboot-bl2 with west flash: {e}")
        # Wait for the ARC chip to boot after bootloader flash.
        wait_arc_boot(asic_id, timeout=timeout, min_chips=min_chips)

    try:
        unlaunched_dut.launch()
    except TwisterHarnessException:
        pytest.exit("Failed to flash DUT")
    except TwisterHarnessTimeoutException:
        pytest.exit("DUT flash timed out")

    # Wait for the ARC chip to boot after bootloader flash.
    wait_arc_boot(asic_id, timeout=timeout, min_chips=min_chips)

    _verify_running_versions(board_name=board_name, asic_id=asic_id)


def _chips_reachable():
    """
    Count chips the driver can talk to, whether or not their ARC has booted.

    detect_chips() raises while a chip is still initializing, which does not
    mean the card fell off the bus.
    """
    try:
        chips = pyluwen.detect_chips_fallible(
            local_only=True, continue_on_failure=True, noc_safe=True
        )
    except BaseException:
        return 0
    return sum(1 for chip in chips if chip.have_comms())


def wait_arc_boot(asic_id, timeout=15, min_chips=None):
    start = time.time()
    needed = asic_id + 1 if min_chips is None else min_chips
    # Attempt to detect the ARC chip for 15 seconds
    timeout = timeout
    while True:
        try:
            chips = pyluwen.detect_chips()
            if len(chips) >= needed:
                logger.info("Detected %d ARC chip(s)", len(chips))
                break
            logger.warning(
                "Detected %d/%d ARC chip(s); rescanning PCIe bus", len(chips), needed
            )
            del chips
        except Exception as e:
            logger.warning("SMC firmware requires a reset. Rescanning PCIe bus: %s", e)
        except BaseException as e:
            # We will continue through these exceptions, since pyluwen
            # sometimes throws rust exceptions when the chip is resetting.
            # log them with a higher severity so we can track them
            logger.error(f"Base exception error while detecting chips: {e}")
        time.sleep(0.5)
        if time.time() - start > timeout:
            # Dump the SMC state for debugging
            smc_test_recovery.recover_smc(asic_id)
            logger.error(f"Did not detect ARC chip within timeout period {timeout}")
            pytest.exit(f"Did not detect ARC chip within timeout period {timeout}")
        # Removing a chip that is merely mid-boot drops the one function we
        # already have, and it may not come back.
        rescan_pcie(remove=_chips_reachable() == 0)
    chip = chips[asic_id]
    try:
        status = chip.axi_read32(ARC_STATUS)
    except Exception as e:
        raise RuntimeError(f"Failed to read ARC status: {e}") from e
    assert (status & 0xFFFF0000) == 0xC0DE0000, "SMC firmware postcode is invalid"
    # Check post code status of firmware
    assert (status & 0xFFFF) >= 0x1D, "SMC firmware boot failed"
    # Remove references to chip objects so pyluwen will close file descriptors.
    # Otherwise these may become stale when SMC resets.
    logger.info("SMC detected")
    return chip


def check_chip_count(board_name):
    chips = pyluwen.detect_chips()
    expected = _expected_chip_count(board_name)
    assert len(chips) == expected, (
        f"expected {expected} BH chips on {board_name}, found {len(chips)}"
    )
    del chips


def upgrade_from_version_test(
    arc_chip_dut,
    tmp_path: Path,
    board_name,
    unlaunched_dut,
    asic_id,
    version,
    dmfw_version_base,
    cmfw_version_base,
    replace_bootloader=False,
):
    if board_name is None:
        pytest.skip("Upgrade test requires --board set, skipping upgrade test")
    if board_name == "bh-galaxy-revc":
        pytest.skip("Upgrade test is not supported on Galaxy revc")

    RECOVERY_URL = "https://github.com/tenstorrent/tt-system-firmware/releases/download/v18.12.2/fw-pack-v18.12.2-recovery.tar.gz"

    tar_recovery = tmp_path / "recovery.tar.gz"
    urlretrieve(RECOVERY_URL, tar_recovery)
    recovery_py = str(
        Path(__file__).parents[3]
        / "scripts/tooling/blackhole_recovery/recover-blackhole.py"
    )
    # versions we want to check upgrading from

    # Galaxy has no recovery solution, but also lacks the DMC- so we don't
    # need to directly flash DMFW to test upgrades. Skip the same path on Loudbox.
    if not _skip_boards(board_name):
        # flash recovery first
        try:
            subprocess.check_call(
                [
                    "python3",
                    recovery_py,
                    tar_recovery,
                    board_name,
                    "--force",
                    "--no-prompt",
                ]
            )
        except subprocess.CalledProcessError as e:
            logger.error(f"blackhole_recovery.py failed with error: {e}")
            assert False

    # flash "base" firmware to update from
    URL = f"https://github.com/tenstorrent/tt-firmware/releases/download/v{version}/fw_pack-{version}.fwbundle"
    targz = tmp_path / "fw_pack.tar.gz"

    urlretrieve(URL, targz)
    try:
        result = subprocess.run(
            [
                "tt-flash",
                str(targz),
                "--force",
                "--allow-major-downgrades",
            ],
            capture_output=True,
            text=True,
        )
        logger.info(f"tt-flash output: {result.stdout}")

        assert "FLASH SUCCESS" in strip_ansi_codes(result.stdout)

    except subprocess.CalledProcessError as e:
        logger.error(
            f"tt-flash flash --fw_tar {targz} --force --allow-major-downgrades: failed with error: {e}\n{result.stdout}"
        )
        assert False

    time.sleep(0.5)
    arc_chip = pyluwen.detect_chips()[asic_id]
    if not _skip_boards(board_name):
        assert dmfw_version_base == read_telem(arc_chip, TAG_DM_APP_FW_VERSION)
    assert cmfw_version_base == read_telem(arc_chip, TAG_CM_FW_VERSION)
    del arc_chip
    # Make sure we see all ASICs after flashing
    check_chip_count(board_name)

    # flash firmware to update to
    _prepare_and_launch_dut(
        unlaunched_dut,
        flash_mcuboot_bl2=replace_bootloader,
        board_name=board_name,
        asic_id=asic_id,
    )
    # Check chip count again
    check_chip_count(board_name)


def pvt_comprehensive_test(arc_chip_dut, asic_id):
    fail_count = 0
    arc_chip = pyluwen.detect_chips()[asic_id]
    # Set high power state
    arc_chip.set_power_state("high")
    test_sensors = [
        (TT_SMC_MSG_READ_TS, 0),
        (TT_SMC_MSG_READ_PD, 19),
        (TT_SMC_MSG_READ_VM, 0),
    ]

    for msg_type, sensor_param in test_sensors:
        response = arc_chip.arc_msg(msg_type, True, False, sensor_param, 0, 5000)

        if response[0] == 0 or response[1] != 0:
            fail_count += 1
            logger.error(
                f"Error {msg_type} response with sensor {sensor_param}: Expected !0,0 Actual: {response[0]},{response[1]}"
            )
    return fail_count


def voltage_monitors_test(arc_chip_dut, asic_id):
    arc_chip = pyluwen.detect_chips()[asic_id]
    fail_count = 0

    vmin = 0.65
    vmax = 0.95

    for sensor_id in range(NUM_VM):
        response = arc_chip.as_bh().arc_msg_buf(
            [TT_SMC_MSG_READ_VM, sensor_id, 0, 0, 0, 0, 0, 0]
        )

        voltage = response[2] / 1000

        if voltage < vmin or voltage > vmax or response[0] != 0:
            fail_count += 1
            logger.error(
                f"Expected voltage between {vmin}..{vmax}, received {voltage} with response {response[0]}"
            )

    return fail_count


def process_detectors_test(arc_chip_dut, asic_id):
    arc_chip = pyluwen.detect_chips()[asic_id]
    fail_count = 0
    fmin = 95
    fmax = 240

    # Set high power state
    arc_chip.set_power_state("high")

    delay_chains = [19, 20, 21]
    for delay_chain in delay_chains:
        for sensor_id in range(NUM_PD):
            response = arc_chip.as_bh().arc_msg_buf(
                [TT_SMC_MSG_READ_PD, delay_chain, sensor_id, 0, 0, 0, 0, 0]
            )

            freq = convert_telemetry_to_float(response[2])

            if freq < fmin or freq > fmax or response[0] != 0:
                fail_count += 1
                logger.error(
                    f"Error in pd message response. Expect frequency {freq} in ({fmin}..{fmax}) with response 0 == {response[0]}"
                )

    return fail_count


def temperature_sensors_test(arc_chip_dut, asic_id):
    arc_chip = pyluwen.detect_chips()[asic_id]
    fail_count = 0
    tmin = 20
    tmax = 80
    for sensor_id in range(NUM_TS):
        response = arc_chip.as_bh().arc_msg_buf(
            [TT_SMC_MSG_READ_TS, sensor_id, 0, 0, 0, 0, 0, 0]
        )

        temp = convert_telemetry_to_float(response[2])
        if temp < tmin or temp > tmax or response[0] != 0:
            fail_count += 1
            logger.error(
                f"Error in temp msg response. Expect temperature {temp} in ({tmin}..{tmax} with response 0 == {response[0]}"
            )

    return fail_count


def test_arc_msg(arc_chip_dut, asic_id):
    """
    Runs a smoke test to verify that the ARC firmware can receive ARC messages
    """
    # Send a test message. We expect response to be incremented by 1
    arc_chip = pyluwen.detect_chips()[asic_id]
    response = arc_chip.arc_msg(TT_SMC_MSG_TEST, True, False, 20, 0, 1000)
    assert response[0] == 21, "SMC did not respond to test message"
    assert response[1] == 0, "SMC response invalid"
    logger.info('SMC ping message response "%d"', response[0])


def _test_cmd(arc_chip, submsg_id, payload):
    """Send TT_SMC_MSG_TEST_CMD with the given submessage ID; payload fills words 1 onward."""
    request = [TT_SMC_MSG_TEST_CMD | submsg_id << 8] + list(payload)
    request += [0] * (8 - len(request))
    return arc_chip.as_bh().arc_msg_buf(request)


def _event_record(arc_chip, type_, source, repeat, cause, data):
    """Send the event record test command; returns (status, wptr after the append)."""
    response = _test_cmd(
        arc_chip,
        TT_SUB_MSG_TEST_EVENT_RECORD,
        [type_ | source << 16, repeat, cause, data[0], data[1], data[2]],
    )
    return response[0] & 0xFF, response[1]


def _read_event(arc_chip, ring, seq):
    base = (
        ring
        + EVENT_RING_HEADER_SIZE
        + (seq % EVENT_RING_NUM_ENTRIES) * EVENT_RING_ENTRY_SIZE
    )
    w = [arc_chip.axi_read32(base + 4 * i) for i in range(8)]
    return {
        "seq": w[0],
        "type": w[1] & 0xFFFF,
        "source": w[1] >> 16,
        "cause": w[2],
        "data": w[3:6],
        "timestamp": w[6] | w[7] << 32,
    }


def test_device_event_ring(arc_chip_dut, asic_id):
    """
    Checks the device event ring through the event record test command: the ring is
    published in telemetry, records round-trip every field in order, invalid requests are
    rejected without changing state, and a full ring drops and counts records.

    A KMD with event support drains the ring on its own. The round trip does not depend on
    the read pointer, and the overflow check runs only when nothing else is draining.
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    ring = read_telem(arc_chip, TAG_EVENT_RING_ADDR)
    assert ring != 0, "Event ring address not published in telemetry"
    header = [arc_chip.axi_read32(ring + 4 * i) for i in range(4)]
    assert header == [
        EVENT_RING_MAGIC,
        EVENT_RING_VERSION,
        EVENT_RING_ENTRY_SIZE,
        EVENT_RING_NUM_ENTRIES,
    ], f"Bad event ring header {[hex(v) for v in header]}"

    def wptr():
        return arc_chip.axi_read32(ring + EVENT_RING_WPTR)

    def rptr():
        return arc_chip.axi_read32(ring + EVENT_RING_RPTR)

    def release():
        arc_chip.axi_write32(ring + EVENT_RING_RPTR, wptr())

    # Invalid event record requests are rejected without appending anything.
    w0 = wptr()
    for type_, repeat in (
        (EVENT_TYPE_EVENTS_SUPPRESSED, 1),
        (EVENT_TYPE_TEST, EVENT_RING_TEST_MAX_REPEAT + 1),
    ):
        status, _ = _event_record(arc_chip, type_, 0, repeat, 0, [0, 0, 0])
        assert status == MSG_STATUS_EINVAL, (
            f"type {type_:#x} repeat {repeat}: status {status}"
        )
    assert wptr() == w0, "Rejected event record request changed wptr"

    # repeat 0 sends only the doorbell.
    status, w = _event_record(arc_chip, EVENT_TYPE_TEST, 0, 0, 0, [0, 0, 0])
    assert status == 0 and w == w0, f"repeat 0: status {status}, wptr {w} (was {w0})"

    # Make room if a previous run left the ring full and nothing drains it.
    n = 8
    if wptr() - rptr() > EVENT_RING_NUM_ENTRIES - n:
        release()

    # Round trip: every field, in order, with data[2] counting up per record.
    source, cause, marker, base = 0x0ABC, 0xC0FFEE, 0x5EED0000 | (w0 & 0xFFFF), 0x1000
    w0 = wptr()
    overflow0 = arc_chip.axi_read32(ring + EVENT_RING_OVERFLOW)
    status, w = _event_record(
        arc_chip, EVENT_TYPE_TEST, source, n, cause, [marker, n, base]
    )
    assert status == 0, f"Event record status {status}"
    assert w == w0 + n, f"wptr {w}, expected {w0 + n}"
    assert arc_chip.axi_read32(ring + EVENT_RING_OVERFLOW) == overflow0, (
        "Records dropped"
    )
    last_ts = 0
    for i in range(n):
        e = _read_event(arc_chip, ring, w0 + i)
        expected = {
            "seq": w0 + i,
            "type": EVENT_TYPE_TEST,
            "source": source,
            "cause": cause,
            "data": [marker, n, base + i],
        }
        assert {k: e[k] for k in expected} == expected, f"Record {i}: {e}"
        assert e["timestamp"] >= last_ts, f"Record {i}: timestamp went backwards"
        last_ts = e["timestamp"]

    # Overflow needs a read pointer nobody else moves; a KMD with event support drains
    # the records above within milliseconds.
    time.sleep(0.5)
    if rptr() == wptr():
        logger.info(
            "Event ring is being drained by the host; skipping the overflow check"
        )
        return

    release()
    w0 = wptr()
    overflow0 = arc_chip.axi_read32(ring + EVENT_RING_OVERFLOW)
    total = EVENT_RING_NUM_ENTRIES + 1
    status, w = _event_record(
        arc_chip, EVENT_TYPE_TEST, source, total, cause, [marker, total, 0]
    )
    try:
        assert status == 0, f"Overflow event record status {status}"
        assert w == w0 + EVENT_RING_NUM_ENTRIES, f"wptr {w}, expected ring to fill"
        dropped = arc_chip.axi_read32(ring + EVENT_RING_OVERFLOW) - overflow0
        assert dropped == 1, f"overflow grew by {dropped}, expected 1"
        for i in (0, EVENT_RING_NUM_ENTRIES - 1):
            e = _read_event(arc_chip, ring, w0 + i)
            assert e["data"][2] == i, f"Kept record {i} has data[2] {e['data'][2]}"
    finally:
        release()


def test_dmc_msg(arc_chip_dut, asic_id):
    """
    Validates the DMC firmware is alive and responding to pings
    """
    # Send an ARC message to ping the DMC, and validate that it is online
    arc_chip = pyluwen.detect_chips()[asic_id]
    response = arc_chip.arc_msg(TT_SMC_MSG_PING_DM, True, False, 0, 0, 1000)
    assert response[0] == 1, "DMC did not respond to ping from SMC"
    assert response[1] == 0, "SMC response invalid"
    logger.info('DMC ping message response "%d"', response[0])


def test_noc_transaction_msg(arc_chip_dut, asic_id):
    """
    Validates TT_SMC_MSG_NOC_TRANSACTION, the message that makes ARC originate
    NOC traffic of its own.

    The ARC tile's NIU master half sends nothing during normal operation, so it
    is the one NIU on the die a NOC test cannot otherwise exercise. This drives
    the message over PCIe the way a coverage test would.

    The target is the Tensix NIU's own config block rather than Tensix L1. The
    NIU runs on the NOC clock and answers whether or not the tile core is
    clocked; L1 does not. Production firmware gates idle Tensix tile clocks
    (NIU_CFG_0 bit TILE_CLK_OFF, see set_tensix_enable()), and a read of a
    gated tile's L1 never returns -- it stalls ARC until the watchdog fires.

    Requires firmware built with CONFIG_TT_BH_ARC_NOC_MSG=y; without it the
    message code is unregistered and every request returns an error.
    """
    NOC_TRANSACTION_OP_READ32 = 0
    NOC_TRANSACTION_OP_WRITE32 = 1

    # Pre-translation ("logical") coordinates, which is what the NOC2AXI TLB
    # consumes -- not NOC0 coordinates. Tensix logical X starts at 1 and
    # logical Y at 2, so (1, 2) is the first Tensix in both the translated and
    # the identity case. This mirrors what GetEnabledTensix() picks in firmware.
    TENSIX_X = 1
    TENSIX_Y = 2

    # Tile-local NIU register block; config register n sits at 0x100 + 4 * n.
    NIU_REGS = 0xFFB20000
    NIU_CFG_0 = NIU_REGS + 0x100
    NOC_ID_LOGICAL = NIU_REGS + 0x100 + 4 * 0x12

    # NOC_ID_LOGICAL holds the tile's own logical coordinate as (y << 6) | x,
    # so a correct read proves the data path and confirms the request landed on
    # the tile we addressed rather than somewhere else.
    EXPECTED_LOGICAL = (TENSIX_Y << 6) | TENSIX_X

    arc_chip = pyluwen.detect_chips()[asic_id]

    def noc_msg(op, noc_id, x, y, addr, data=0, count=1):
        word0 = TT_SMC_MSG_NOC_TRANSACTION | (op << 8) | (noc_id << 16)
        word1 = x | (y << 8)
        return arc_chip.as_bh().arc_msg_buf(
            [word0, word1, addr & 0xFFFFFFFF, addr >> 32, data, count, 0, 0]
        )

    # Malformed requests are rejected before the TLB is touched, so these cost
    # no NOC traffic and cannot hang anything.
    rejected = [
        ("unknown op", (0x7F, 0, TENSIX_X, TENSIX_Y, NOC_ID_LOGICAL)),
        ("noc_id 2", (NOC_TRANSACTION_OP_READ32, 2, TENSIX_X, TENSIX_Y, NOC_ID_LOGICAL)),
        ("x == 32", (NOC_TRANSACTION_OP_READ32, 0, 32, TENSIX_Y, NOC_ID_LOGICAL)),
        ("y == 32", (NOC_TRANSACTION_OP_READ32, 0, TENSIX_X, 32, NOC_ID_LOGICAL)),
        (
            "misaligned address",
            (NOC_TRANSACTION_OP_READ32, 0, TENSIX_X, TENSIX_Y, NOC_ID_LOGICAL + 1),
        ),
    ]
    for desc, args in rejected:
        response = noc_msg(*args)
        assert response[0] != 0, f"SMC accepted a request it should reject: {desc}"

    # A read of a tile that never responds stalls ARC with no bus timeout, and
    # the watchdog is the only way back. Arm it before issuing one, and put it
    # back afterwards so later tests see the state they expect.
    wdt_timeout = 1000
    arc_chip.arc_msg(TT_SMC_MSG_SET_WDT, True, False, wdt_timeout, 0, 1000)
    try:
        response = noc_msg(
            NOC_TRANSACTION_OP_READ32, 0, TENSIX_X, TENSIX_Y, NOC_ID_LOGICAL
        )
        assert response[0] == 0, (
            f"ARC-originated NOC read failed with status {response[0]}"
        )
        assert response[1] == EXPECTED_LOGICAL, (
            f"NOC({TENSIX_X},{TENSIX_Y}) NOC_ID_LOGICAL: read back "
            f"0x{response[1]:04x}, expected 0x{EXPECTED_LOGICAL:04x}"
        )

        # Exercise the write path without disturbing the card: read NIU_CFG_0,
        # write the same value back, then read it again. The write is posted,
        # so its own response says nothing about whether it landed -- the
        # read-back is what proves it reached the tile.
        response = noc_msg(
            NOC_TRANSACTION_OP_READ32, 0, TENSIX_X, TENSIX_Y, NIU_CFG_0
        )
        assert response[0] == 0, (
            f"ARC-originated NOC read of NIU_CFG_0 failed with status {response[0]}"
        )
        niu_cfg_0 = response[1]

        response = noc_msg(
            NOC_TRANSACTION_OP_WRITE32, 0, TENSIX_X, TENSIX_Y, NIU_CFG_0, niu_cfg_0
        )
        assert response[0] == 0, (
            f"ARC-originated NOC write failed with status {response[0]}"
        )

        response = noc_msg(
            NOC_TRANSACTION_OP_READ32, 0, TENSIX_X, TENSIX_Y, NIU_CFG_0
        )
        assert response[0] == 0, (
            f"ARC-originated NOC read-back failed with status {response[0]}"
        )
        assert response[1] == niu_cfg_0, (
            f"NOC({TENSIX_X},{TENSIX_Y}) NIU_CFG_0: read back "
            f"0x{response[1]:08x}, expected 0x{niu_cfg_0:08x}"
        )
    finally:
        # 0 disables the watchdog.
        arc_chip.arc_msg(TT_SMC_MSG_SET_WDT, True, False, 0, 0, 1000)

    logger.info(
        "ARC originated NOC read+write to logical NOC(%d,%d) NIU config space",
        TENSIX_X,
        TENSIX_Y,
    )


def test_counter_msg(arc_chip_dut, asic_id):
    """
    Validates the counter ARC message by exercising GET, FREEZE and CLEAR
    sub-commands on each throttler arbiter and checking return code == 0.
    """
    COUNTER_CMD_GET = 0
    COUNTER_CMD_CLEAR = 1
    COUNTER_CMD_FREEZE = 2
    COUNTER_BANK_THROTTLERS = 0
    COUNTER_THROTTLER_MASK_ALL = 0x3FF
    THROTTLER_NUM_ARBITERS = 9

    arc_chip = pyluwen.detect_chips()[asic_id]

    for arb in range(THROTTLER_NUM_ARBITERS):
        response = arc_chip.as_bh().arc_msg_buf(
            [
                TT_SMC_MSG_COUNTER,
                COUNTER_CMD_GET | (COUNTER_BANK_THROTTLERS << 8) | (arb << 16),
                0,
                0,
                0,
                0,
                0,
                0,
            ]
        )
        assert response[0] == 0, f"Counter GET arb={arb} failed with rc={response[0]}"
        logger.info("Throttler counter[%d]: count=%d", arb, response[2])

    response = arc_chip.arc_msg(
        TT_SMC_MSG_COUNTER,
        arg0=COUNTER_CMD_FREEZE | (COUNTER_BANK_THROTTLERS << 8),
        arg1=COUNTER_THROTTLER_MASK_ALL,
    )
    assert response[0] == 0, f"Counter FREEZE failed with rc={response[0]}"

    response = arc_chip.arc_msg(
        TT_SMC_MSG_COUNTER,
        arg0=COUNTER_CMD_CLEAR | (COUNTER_BANK_THROTTLERS << 8),
        arg1=COUNTER_THROTTLER_MASK_ALL,
    )
    assert response[0] == 0, f"Counter CLEAR failed with rc={response[0]}"


def test_boot_status(arc_chip_dut, asic_id):
    """
    Validates the boot status of the ARC firmware
    """
    arc_chip = pyluwen.detect_chips()[asic_id]
    status = arc_chip.axi_read32(BOOT_STATUS)
    err = arc_chip.axi_read32(ERROR_STATUS0)

    assert (status >> 1) & 0x3 == 0x2, "SMC HW boot status is not valid"
    assert err == 0, "FW Init error"


def test_reset_unit_post_init(arc_chip_dut, asic_id):
    """
    Validates reset-unit register state after SMC init
    """
    # Re-init so register state is independent of prior tests
    assert smi_reset_test(asic_id), "tt-smi reset failed before reset-unit check"
    arc_chip = pyluwen.detect_chips()[asic_id]

    checks = [
        (
            "global_reset",
            RESET_UNIT_GLOBAL_RESET_ADDR,
            TT_BH_GLOBAL_RESET_POST_INIT,
        ),
        ("eth_reset", RESET_UNIT_ETH_RESET_ADDR, TT_BH_ETH_RESET_POST_INIT),
        ("ddr_reset", RESET_UNIT_DDR_RESET_ADDR, TT_BH_DDR_RESET_POST_INIT),
        (
            "l2cpu_reset",
            RESET_UNIT_L2CPU_RESET_ADDR,
            TT_BH_L2CPU_TILE_MASK,
        ),
    ]
    for i in range(NUM_TENSIX_RESET_BANKS):
        checks.append(
            (
                f"tensix_reset{i}",
                RESET_UNIT_TENSIX_RESET_BASE + i * 4,
                TT_BH_ALL_LINES_DEASSERTED,
            )
        )
        checks.append(
            (
                f"tensix_risc_reset{i}",
                RESET_UNIT_TENSIX_RISC_RESET_BASE + i * 4,
                TT_BH_ALL_LINES_DEASSERTED,
            )
        )

    failures = []
    for name, addr, expected in checks:
        actual = arc_chip.axi_read32(addr)
        logger.info(
            "%s @ 0x%08x = 0x%08x (expect 0x%08x)", name, addr, actual, expected
        )
        if actual != expected:
            failures.append(f"{name}: got 0x{actual:08x}, want 0x{expected:08x}")

    assert not failures, "Reset-unit post-init mismatch:\n  " + "\n  ".join(failures)


def test_smbus_status(arc_chip_dut, asic_id):
    """
    Validates that the SMBUS tests run from the DMC firmware passed
    """
    # We have limited visibility into the DMC firmware, so we read
    # the ARC scratch register the DMC should have set within SMBUS
    # tests to check that they passed
    arc_chip = pyluwen.detect_chips()[asic_id]
    ARC_SCRATCH_63 = 0x80030400 + (63 * 4)
    status = arc_chip.axi_read32(ARC_SCRATCH_63)
    assert status == 0xFEEDFACE, "SMC firmware did not pass SMBUS tests"
    logger.info('SMC SMBUS status: "0x%x"', status)


def test_flash_write(arc_chip_dut, asic_id):
    """
    Validates that flash read/write works via pyluwen,
    since this is the same interface used by tt-flash
    """
    SPI_RX_TRAIN_ADDR = 0x13FFC
    SPI_RX_TRAIN_DATA = 0xA5A55A5A
    SCRATCH_REGION = 0x2800000
    SCRATCH_REGION_SIZE = 0x10000
    WRITE_SIZE = 0x8000
    NUM_ITERATIONS = 5

    arc_chip = pyluwen.detect_chips()[asic_id]
    # Read the SPI RX training region and validate that it is correct
    data = bytes(4)
    check_data = SPI_RX_TRAIN_DATA.to_bytes(4, byteorder="little")
    arc_chip.as_bh().spi_read(SPI_RX_TRAIN_ADDR, data)
    assert data == check_data, "SMC SPI RX training region is not valid"
    logger.info(
        f"SPI RX training region: 0x{int.from_bytes(data, byteorder='little'):x}"
    )

    # To best simulate the write pattern of tt-flash, write large chunks
    for i in range(NUM_ITERATIONS):
        for addr in range(
            SCRATCH_REGION, SCRATCH_REGION + SCRATCH_REGION_SIZE, WRITE_SIZE
        ):
            data = bytes(os.urandom(WRITE_SIZE))
            check_data = bytes(WRITE_SIZE)
            arc_chip.as_bh().spi_write(addr, data)
            arc_chip.as_bh().spi_read(addr, check_data)

            assert data == check_data, "SMC SPI write failed"
            logger.info(f"Write to scratch region: 0x{addr:x} passed")
        logger.info("Flash test %d of %d passed", i + 1, NUM_ITERATIONS)


def get_int_version_from_file(filename) -> int:
    with open(filename, "r") as f:
        version_data = f.readlines()
    version_dict = {}
    for line in version_data:
        if line:
            # Split the line into key-value pairs
            key_value = line.split("=")
            key = key_value[0].strip()

            if len(key_value) == 2:
                key = key_value[0].strip()
                try:
                    value = int(key_value[1].strip(), 0)
                except ValueError:
                    # Some values are strings
                    value = key_value[1].strip()
                version_dict[key] = value
            else:
                version_dict[key] = None

    if version_dict["EXTRAVERSION"]:
        version_rc = int(re.sub(r"[^\d]", "", version_dict["EXTRAVERSION"]))
    else:
        # version_dict["EXTRAVERSION"] is None or an empty string
        version_rc = 0

    version_int = (
        version_dict["VERSION_MAJOR"] << 24
        | version_dict["VERSION_MINOR"] << 16
        | version_dict["PATCHLEVEL"] << 8
        | version_rc
    )
    return version_int


def arc_watchdog_test(asic_id):
    """
    Helper to run ARC watchdog test. Returns True on pass, or False on
    failure
    """
    arc_chip = pyluwen.detect_chips()[asic_id]
    wdt_timeout = 1000
    # Setup ARC watchdog for a 1000ms timeout
    arc_chip.arc_msg(TT_SMC_MSG_SET_WDT, True, False, wdt_timeout, 0, 1000)
    # Sleep 1500, make sure we can still ping arc
    time.sleep(1.5)
    response = arc_chip.arc_msg(TT_SMC_MSG_TEST, True, False, 1, 0, 1000)
    if response[0] != 2:
        logger.warning("SMC did not respond to test message")
        return False
    if response[1] != 0:
        logger.warning("SMC response invalid")
        return False
    # Clear the ARC hang register- this should be set during a watchdog reset
    arc_chip.axi_write32(ARC_HANG_PC_REG_ADDR, 0)
    # Halt the ARC cores.
    arc_chip.axi_write32(ARC_MISC_CTRL, 0xF0)
    del arc_chip
    # Make sure we can still detect ARC core after 500 ms
    time.sleep(0.5)
    try:
        arc_chip = pyluwen.detect_chips()[asic_id]
        hang_pc = arc_chip.axi_read32(ARC_HANG_PC_REG_ADDR)
        if hang_pc != 0:
            logger.error(
                "DMC reset too early (hang PC set), ARC should still be online"
            )
            return False
    except Exception:
        # Ideally we would catch a more specific exception here, but pyluwen
        # does not currently have specific exception types
        logger.error("DMC reset too early, ARC should still be online")
        return False
    # Delay 600 more ms. Make sure the ARC has been reset.
    time.sleep(0.6)
    # Delete arc chip object, to make sure pyluwen drops open file descriptors
    del arc_chip
    try:
        arc_chip = pyluwen.detect_chips()[asic_id]
        hang_pc = arc_chip.axi_read32(ARC_HANG_PC_REG_ADDR)
        del arc_chip
        # If the ARC chip was reset, the hang program counter should have been set
        if hang_pc == 0:
            logger.warning(
                "ARC did not reset, waiting 10 additional seconds to see if ARC core resets"
            )
            time.sleep(10)
            rescan_pcie()
            arc_chip = wait_arc_boot(asic_id)
            hang_pc = arc_chip.axi_read32(ARC_HANG_PC_REG_ADDR)
            del arc_chip
            if hang_pc == 0:
                logger.error("ARC core was not reset after ten seconds")
                return False
    except Exception:
        # We expect an exception here since the ARC should be resetting
        pass
    except BaseException as e:
        # We will continue through these exceptions, since pyluwen
        # sometimes throws rust exceptions when the chip is resetting.
        # log them with a higher severity so we can track them
        logger.error(f"Base exception error while detecting chips: {e}")
    # Delay a bit, then rescan PCIe
    time.sleep(1.0)
    # Rescan PCIe, and see if ARC chip has been reset
    rescan_pcie()
    arc_chip = wait_arc_boot(asic_id)
    hang_pc = arc_chip.axi_read32(ARC_HANG_PC_REG_ADDR)
    if hang_pc == 0:
        logger.error("ARC core was not reset, but PCIe device re-enumerated?")
        return False
    logger.info(f"ARC was reset, hang PC 0x{hang_pc:08X}")
    # Make sure ARC can still ping the DMC
    response = arc_chip.arc_msg(TT_SMC_MSG_PING_DM, True, False, 0, 0, 1000)
    if response[0] != 1:
        logger.warning("DMC did not respond to ping after reset")
        return False
    if response[1] != 0:
        logger.warning("SMC response invalid after reset")
        return False
    logger.info('DMC ping message response "%d"', response[0])
    return True


def test_arc_watchdog(arc_chip_dut, asic_id):
    """
    Validates that the DMC firmware watchdog for the ARC will correctly
    reset the chip
    """
    assert arc_watchdog_test(asic_id), "ARC watchdog test failed"


def pcie_fw_load_time_test(asic_id):
    """
    Helper to run PCIe FW load time test. Returns True if passed, False if failed
    """
    arc_chip = pyluwen.detect_chips()[asic_id]
    duration_deadline = 40  # 40 ms.
    pcie_init_cpl_time = arc_chip.axi_read32(PCIE_INIT_CPL_TIME_REG_ADDR)
    cmfw_start_time = arc_chip.axi_read32(CMFW_START_TIME_REG_ADDR)
    arc_start_time = arc_chip.axi_read32(ARC_START_TIME_REG_ADDR)
    # Wait up to 5 seconds for DMC to boot and sync with ARC
    timeout = time.time() + 5
    while arc_start_time == 0 and time.time() < timeout:
        # Wait for the DMC to report the ARC start time
        logger.info("Waiting for ARC start time to be set...")
        time.sleep(0.1)
        arc_start_time = arc_chip.axi_read32(ARC_START_TIME_REG_ADDR)

    if arc_start_time == 0:
        logger.warning("DMC never reported ARC start time")
        return False

    duration_in_ms = (pcie_init_cpl_time - arc_start_time) / REFCLK_HZ * 1000

    logger.info(
        f"BOOTROM start timestamp: {arc_start_time}, "
        f"CMFW start timestamp: {cmfw_start_time}, "
        f"PCIe init completion timestamp: {pcie_init_cpl_time}."
    )

    if duration_in_ms > duration_deadline:
        logger.warning(
            f"PCIe firmware load time exceeded {duration_deadline}ms: {duration_in_ms:.4f}ms"
        )
        return False

    return True


def test_pcie_fw_load_time(arc_chip_dut, asic_id):
    """
    Checks PCIe firmware load time is within 40ms.
    This test needs to be run after production reset.
    """
    assert pcie_fw_load_time_test(asic_id), "PCIe firmware load time test failed"


def test_fw_bundle_version(arc_chip_dut, asic_id):
    """
    Checks that the fw bundle version in telemetry matches the repo
    """
    arc_chip = pyluwen.detect_chips()[asic_id]
    telemetry = arc_chip.get_telemetry()

    exp_bundle_version = get_int_version_from_file(SCRIPT_DIR.parents[2] / "VERSION")
    assert telemetry.fw_bundle_version == exp_bundle_version, (
        f"Firmware bundle version mismatch: {telemetry.fw_bundle_version:#010x} != {exp_bundle_version:#010x}"
    )
    logger.info(f"FW bundle version: {telemetry.fw_bundle_version:#010x}")


def test_telemetry_asic_id_from_functional_efuse(arc_chip_dut, asic_id):
    """Validate ASIC ID telemetry tags are sourced from functional efuse words."""
    arc_chip = pyluwen.detect_chips()[asic_id]

    asic_id_low_word_idx = FUSE_ASIC_ID_LOW_START_BIT // 32
    asic_id_high_word_idx = FUSE_ASIC_ID_HIGH_START_BIT // 32

    expected_low = read_functional_efuse_word(arc_chip, asic_id_low_word_idx)
    expected_high = read_functional_efuse_word(arc_chip, asic_id_high_word_idx)

    telem_high = read_telem(arc_chip, TAG_ASIC_ID_HIGH)
    telem_low = read_telem(arc_chip, TAG_ASIC_ID_LOW)

    assert telem_high == expected_high, (
        f"TAG_ASIC_ID_HIGH mismatch: telemetry=0x{telem_high:08x}, "
        f"efuse=0x{expected_high:08x}"
    )
    assert telem_low == expected_low, (
        f"TAG_ASIC_ID_LOW mismatch: telemetry=0x{telem_low:08x}, "
        f"efuse=0x{expected_low:08x}"
    )


def test_gddr_mrisc_telemetry(arc_chip_dut, asic_id, board_name):
    """
    TAG_GDDR_MRISC_NOC2AXI_PORT and TAG_GDDR_MRISC_TRANSLATED_ROW match the
    board's MRISC port layout for its GDDR harvesting
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    enabled = read_telem(arc_chip, gddr_mrisc_layout.TAG_ENABLED_GDDR)
    translation = bool(read_telem(arc_chip, gddr_mrisc_layout.TAG_NOC_TRANSLATION))
    expected = gddr_mrisc_layout.telemetry_words(
        enabled, gddr_mrisc_layout.board_layout(board_name), translation
    )
    actual = (
        read_telem(arc_chip, gddr_mrisc_layout.TAG_GDDR_MRISC_NOC2AXI_PORT),
        read_telem(arc_chip, gddr_mrisc_layout.TAG_GDDR_MRISC_TRANSLATED_ROW),
    )
    assert actual == expected, (
        f"GDDR enabled {enabled:#04x}: got ({actual[0]:#010x}, {actual[1]:#010x}), "
        f"expected ({expected[0]:#010x}, {expected[1]:#010x})"
    )


def smi_reset_test(asic_id):
    """
    Helper to run tt-smi reset test. Returns True if test passed, False otherwise
    """
    smi_reset_cmd = "tt-smi -r --eth_train_skip"
    smi_reset_result = subprocess.run(
        smi_reset_cmd.split(), capture_output=True, check=False
    )
    if smi_reset_result.returncode != 0:
        logger.warning(f"'tt-smi -r' failed: {smi_reset_result.stdout.decode()}")
        smc_test_recovery.recover_smc(asic_id)

    return smi_reset_result.returncode == 0


def smi_reset_with_eth(asic_id):
    """
    Helper to run tt-smi reset test with ethernet training. Returns True if test passed, False otherwise
    """
    smi_reset_cmd = "tt-smi -r"
    smi_reset_result = subprocess.run(
        smi_reset_cmd.split(), capture_output=True, check=False
    )
    if smi_reset_result.returncode != 0:
        logger.warning(
            f"'tt-smi -r' with ethernet training failed: {smi_reset_result.stdout.decode()}"
        )
        smc_test_recovery.recover_smc(asic_id)

    return smi_reset_result.returncode == 0


def test_smi_reset(arc_chip_dut, asic_id):
    """
    Checks that tt-smi resets are working successfully
    """
    total_tries = 10
    fail_count = 0
    for i in range(total_tries):
        logger.info(f"Iteration {i}:")
        result = smi_reset_test(asic_id)

        if not result:
            logger.warning(f"tt-smi reset failed on iteration {i}")
            fail_count += 1

    logger.info(f"'tt-smi -r' failed {fail_count}/{total_tries} times.")
    assert fail_count == 0, "'tt-smi -r' failed a non-zero number of times."


def test_smi_reset_with_eth(arc_chip_dut, asic_id):
    """
    Checks that tt-smi resets with ethernet training are working successfully
    """
    # Ethernet training takes significantly longer, so we reduce the number of
    # iterations to keep test runtime reasonable, while still providing some confidence in stability
    total_tries = 2
    fail_count = 0
    for i in range(total_tries):
        logger.info(f"Iteration {i}:")
        result = smi_reset_with_eth(asic_id)

        if not result:
            logger.warning(
                f"tt-smi reset with ethernet training failed on iteration {i}"
            )
            fail_count += 1

    logger.info(
        f"'tt-smi -r' with ethernet training failed {fail_count}/{total_tries} times."
    )
    assert fail_count == 0, (
        "'tt-smi -r' with ethernet training failed a non-zero number of times."
    )


def dirty_reset_test():
    """
    Helper to execute dirty reset test. Returns True if test passes, False otherwise
    """
    openocd_timeout = 30  # seconds to wait for OpenOCD to reset the DMC
    timeout = 60  # seconds to wait for SMC boot

    # Use dmc-reset script as a library to reset the DMC
    def args():
        return None

    args.config = dmc_reset.DEFAULT_DMC_CFG
    args.debug = 1
    args.openocd = dmc_reset.DEFAULT_OPENOCD
    args.scripts = dmc_reset.DEFAULT_SCRIPTS_DIR
    args.jtag_id = None
    args.hexfile = None
    args.timeout = openocd_timeout

    ret = dmc_reset.reset_dmc(args)
    if ret != os.EX_OK:
        logger.warning("DMC reset failed")
        return False
    ret = dmc_reset.wait_for_smc_boot(timeout)
    if ret != os.EX_OK:
        logger.warning("SMC did not boot after dirty reset")
        return False
    return True


@pytest.mark.skipif(
    "os.getenv('BOARD') in ('bh-galaxy', 'loudbox', 'quietbox2')",
    reason="Galaxy: no DMC path; Loudbox/Quietbox2: no STLink for OpenOCD dirty reset",
)
def test_dirty_reset():
    """
    Checks that the SMC comes up correctly after a "dirty" reset, where the
    DMC resets without the SMC requesting it. This is similar to the conditions
    that might be encountered after a NOC hang
    """
    total_tries = 10
    fail_count = 0
    allowed_failures = 1

    for i in range(total_tries):
        logger.info(f"Iteration {i}:")
        result = dirty_reset_test()
        if not result:
            logger.warning(f"dirty reset failed on iteration {i}")
            fail_count += 1
        else:
            logger.info(f"dirty reset passed on iteration {i}")

    logger.info(f"dirty reset failed {fail_count}/{total_tries} times.")
    assert fail_count <= allowed_failures, (
        f"dirty reset failed {fail_count}/{total_tries} times (allowed {allowed_failures} failures)."
    )


def tensix_reset_sequence(arc_chip):
    """
    Careful sequence to reset all the Tensixes
    """
    TENSIX_RISC_RESET_ADDR = [0x80030040 + i * 4 for i in range(8)]
    SOFT_RESET_ADDR = 0xFFB121B0
    SOFT_RESET_DATA = 0x47800

    # Force AICLK to safe frequency
    arc_chip.arc_msg(TT_SMC_MSG_FORCE_AICLK, arg0=250, arg1=0)
    # Clear RISC reset registers
    for addr in TENSIX_RISC_RESET_ADDR:
        arc_chip.axi_write32(addr, 0)

    # The tensix reset message
    response = arc_chip.arc_msg(TT_SMC_MSG_TOGGLE_TENSIX_RESET)
    assert response[1] == 0, "SMC response invalid to toggle tensix reset message"
    response = arc_chip.arc_msg(TT_SMC_MSG_REINIT_TENSIX)
    assert response[1] == 0, "SMC response invalid to reinit tensix message"

    # Set soft reset registers inside Tensix
    arc_chip.noc_broadcast32(1, SOFT_RESET_ADDR, SOFT_RESET_DATA)

    # Release RISC reset registers
    for addr in TENSIX_RISC_RESET_ADDR:
        arc_chip.axi_write32(addr, 0xFFFFFFFF)

    # Unforce AICLK
    arc_chip.arc_msg(TT_SMC_MSG_FORCE_AICLK, arg0=0, arg1=0)


def test_tensix_reset(arc_chip_dut, asic_id):
    """
    Validates the Tensix reset sequence
    """
    # Unused register in Tensix. Use bit 0 as a scratch bit
    # "PREFECTH" is a typo carried over from the register name in the RTL
    arc_chip = pyluwen.detect_chips()[asic_id]

    try:
        arc_chip.set_power_state("high")
    except Exception:
        logger.info("No driver support for power IOCTL; continue.")

    ETH_RISC_PREFECTH_CTRL_ADDR = 0xFFB120B8
    # This Tensix coordinate (1-2) should be available in all current harvesting configs
    scratch_set = arc_chip.noc_read32(
        noc_id=0, x=1, y=2, addr=ETH_RISC_PREFECTH_CTRL_ADDR
    )
    scratch_set |= 1  # Set bit 0 as a scratch flag

    for i in range(10):
        logger.info(f"Starting Tensix reset test iteration {i}")
        # Set scratch bit before reset
        arc_chip.noc_write32(
            noc_id=0, x=1, y=2, addr=ETH_RISC_PREFECTH_CTRL_ADDR, data=scratch_set
        )

        tensix_reset_sequence(arc_chip)

        # Check that the Tensix reset worked by checking the scratch bit is cleared
        scratch_get = arc_chip.noc_read32(
            noc_id=0, x=1, y=2, addr=ETH_RISC_PREFECTH_CTRL_ADDR
        )
        assert scratch_get & 1 == 0, (
            "Tensix scratch bit not cleared. Tensix reset failed"
        )

        logger.info(f"Tensix reset test iteration {i} passed")


def _logical_tensix_x_coords(enabled_cols: int) -> list[int]:
    """Return valid logical NOC0 X coordinates for enabled tensix columns.

    Translation fills logical X 1..7 (left half) then 10..16 (right half)
    with good columns in ascending physical NOC0 X order.  Harvested columns
    are pushed to the high end of the right half.
    """
    num_enabled = enabled_cols.bit_count()
    left_count = min(7, num_enabled)
    right_count = max(0, num_enabled - 7)
    return list(range(1, 1 + left_count)) + list(range(10, 10 + right_count))


def test_tensix_reset_single(arc_chip_dut, asic_id):
    """
    Reset every non-harvested tensix one at a time and verify that only the
    target tile is affected.  For each tile the test:

    1. Writes a sentinel pattern to every enabled tile.
    2. Resets one tile and checks its register is cleared.
    3. Reads every *other* tile and checks the pattern is still intact.
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    TENSIX_NOC_Y = list(range(2, 12))
    TRISC0_RESET_PC = 0xFFB12228
    PATTERN = 0xA5A5

    enabled_cols = int(arc_chip.get_telemetry().tensix_enabled_col)
    assert enabled_cols != 0, "tensix_enabled_col is zero"

    valid_x = _logical_tensix_x_coords(enabled_cols)
    all_tiles = [(x, y) for x in valid_x for y in TENSIX_NOC_Y]

    arc_chip.set_power_state("high")

    # Write pattern to every tile once up front
    for x, y in all_tiles:
        arc_chip.noc_write32(noc_id=0, x=x, y=y, addr=TRISC0_RESET_PC, data=PATTERN)

    failed = 0

    for target_x, target_y in all_tiles:
        # Reset the target tile
        response = arc_chip.arc_msg(
            TT_SMC_MSG_TOGGLE_SINGLE_TENSIX_RESET,
            arg0=target_x | (target_y << 8),
        )
        if response[1] != 0:
            failed += 1
            arc_chip.noc_write32(
                noc_id=0, x=target_x, y=target_y, addr=TRISC0_RESET_PC, data=PATTERN
            )
            continue

        # Verify the target tile was cleared
        val = arc_chip.noc_read32(
            noc_id=0, x=target_x, y=target_y, addr=TRISC0_RESET_PC
        )
        if val != 0:
            failed += 1
            arc_chip.noc_write32(
                noc_id=0, x=target_x, y=target_y, addr=TRISC0_RESET_PC, data=PATTERN
            )
            continue

        # Verify no other tile was affected
        for x, y in all_tiles:
            if (x, y) == (target_x, target_y):
                continue
            val = arc_chip.noc_read32(noc_id=0, x=x, y=y, addr=TRISC0_RESET_PC)
            if val != PATTERN:
                failed += 1
                break

        # Restore pattern on the reset tile before moving to the next
        arc_chip.noc_write32(
            noc_id=0, x=target_x, y=target_y, addr=TRISC0_RESET_PC, data=PATTERN
        )

    assert failed == 0, f"{failed}/{len(all_tiles)} tiles failed"


def test_tensix_efuse_harvested(arc_chip_dut, asic_id):
    """
    Validates that TAG_EFUSE_HARVESTED_TENSIX_COL matches the Tensix columns
    harvested by the ATE and SLT efuses, and that it never reports an enabled
    column.
    """
    TENSIX_COL_MASK = 0x3FFF

    arc_chip = pyluwen.detect_chips()[asic_id]
    enabled = read_telem(arc_chip, TAG_ENABLED_TENSIX_COL)
    efuse = read_telem(arc_chip, TAG_EFUSE_HARVESTED_TENSIX_COL)

    logger.info(
        f"Tensix columns enabled: {enabled:#06x}, efuse harvested: {efuse:#06x}, "
        f"soft harvested: {TENSIX_COL_MASK & ~(enabled | efuse):#06x}"
    )

    assert (efuse & ~TENSIX_COL_MASK) == 0, "Efuse mask outside Tensix columns"
    assert (enabled & efuse) == 0, "Enabled column reported as efuse harvested"

    if not harvest_fuses_valid(arc_chip):
        assert efuse == 0, "Efuse harvesting reported for a part with invalid fuses"
        return

    ate = 0
    for row in range(NUM_TENSIX_ROWS):
        start = (
            FUSE_ATE_TENSIX_ROW0_TEST_STATUS_START_BIT
            + row * FUSE_ATE_TENSIX_ROW_STRIDE
        )
        ate |= read_functional_efuse_field(
            arc_chip, start, start + FUSE_ATE_TENSIX_ROW_STRIDE - 1
        )
    ate &= TENSIX_COL_MASK

    slt_version = slt_fuse_map_version(arc_chip)
    slt = read_functional_efuse_field(
        arc_chip,
        FUSE_SLT_HARVESTED_TENSIX_COLUMNS_START_BIT,
        FUSE_SLT_HARVESTED_TENSIX_COLUMNS_END_BIT,
    )
    logger.info(
        f"ATE columns: {ate:#06x}, SLT fuse map v{slt_version}, SLT columns: {slt:#06x}"
    )

    if slt_version == 0:
        expected = ate
    elif slt_version == 1:
        # Fuse map v1 stores NOC X coordinates and infers a column from the
        # binning fuse (SYS-1035), so only bound the result
        assert (ate & ~efuse) == 0, "ATE-harvested column missing from efuse mask"
        return
    else:
        expected = ate | (slt & TENSIX_COL_MASK)

    assert efuse == expected, (
        f"Efuse mask {efuse:#06x} does not match fuses {expected:#06x}"
    )


def test_gddr_efuse_harvested(arc_chip_dut, asic_id):
    """
    Validates that TAG_EFUSE_HARVESTED_GDDR matches the GDDR instances
    harvested by the ATE and SLT efuses, and that it never reports an enabled
    instance.
    """
    GDDR_MASK = 0xFF

    arc_chip = pyluwen.detect_chips()[asic_id]
    enabled = read_telem(arc_chip, TAG_ENABLED_GDDR)
    efuse = read_telem(arc_chip, TAG_EFUSE_HARVESTED_GDDR)

    logger.info(
        f"GDDR enabled: {enabled:#04x}, efuse harvested: {efuse:#04x}, "
        f"soft harvested: {GDDR_MASK & ~(enabled | efuse):#04x}"
    )

    assert (efuse & ~GDDR_MASK) == 0, "Efuse mask outside GDDR instances"
    assert (enabled & efuse) == 0, "Enabled instance reported as efuse harvested"

    if not harvest_fuses_valid(arc_chip):
        assert efuse == 0, "Efuse harvesting reported for a part with invalid fuses"
        return

    ate = read_functional_efuse_field(
        arc_chip, FUSE_ATE_DDR_TEST_STATUS_START_BIT, FUSE_ATE_DDR_TEST_STATUS_END_BIT
    )

    slt_version = slt_fuse_map_version(arc_chip)
    slt = 0
    for start, end in (
        (FUSE_SLT_DDR_TEST_STATUS_12G_START_BIT, FUSE_SLT_DDR_TEST_STATUS_12G_END_BIT),
        (FUSE_SLT_DDR_TEST_STATUS_14G_START_BIT, FUSE_SLT_DDR_TEST_STATUS_14G_END_BIT),
        (FUSE_SLT_DDR_TEST_STATUS_16G_START_BIT, FUSE_SLT_DDR_TEST_STATUS_16G_END_BIT),
    ):
        slt |= read_functional_efuse_field(arc_chip, start, end)
    logger.info(
        f"ATE instances: {ate:#04x}, SLT fuse map v{slt_version}, SLT instances: {slt:#04x}"
    )

    if slt_version == 0:
        expected = ate
    else:
        if slt_version <= 2:
            # Firmware ignores SLT GDDR3 failures for fuse map <= v2 (SYS-1065)
            slt &= ~(1 << 3)
        expected = ate | slt

    assert efuse == expected & GDDR_MASK, (
        f"Efuse mask {efuse:#04x} does not match fuses {expected & GDDR_MASK:#04x}"
    )


def test_eth_efuse_harvested(arc_chip_dut, asic_id):
    """
    Validates that TAG_EFUSE_HARVESTED_ETH matches the Ethernet instances
    harvested by the ATE and SLT efuses, and that it never reports an enabled
    instance.
    """
    ETH_MASK = 0x3FFF

    arc_chip = pyluwen.detect_chips()[asic_id]
    enabled = read_telem(arc_chip, TAG_ENABLED_ETH)
    efuse = read_telem(arc_chip, TAG_EFUSE_HARVESTED_ETH)

    logger.info(
        f"ETH enabled: {enabled:#06x}, efuse harvested: {efuse:#06x}, "
        f"soft harvested: {ETH_MASK & ~(enabled | efuse):#06x}"
    )

    assert (efuse & ~ETH_MASK) == 0, "Efuse mask outside ETH instances"
    assert (enabled & efuse) == 0, "Enabled instance reported as efuse harvested"

    if not harvest_fuses_valid(arc_chip):
        assert efuse == 0, "Efuse harvesting reported for a part with invalid fuses"
        return

    ate = read_functional_efuse_field(
        arc_chip,
        FUSE_ATE_ETH_CTRL_TEST_STATUS_START_BIT,
        FUSE_ATE_ETH_CTRL_TEST_STATUS_END_BIT,
    )

    slt_version = slt_fuse_map_version(arc_chip)
    slt = read_functional_efuse_field(
        arc_chip,
        FUSE_SLT_ETH_CTRL_TEST_STATUS_START_BIT,
        FUSE_SLT_ETH_CTRL_TEST_STATUS_END_BIT,
    )
    logger.info(
        f"ATE instances: {ate:#06x}, SLT fuse map v{slt_version}, SLT instances: {slt:#06x}"
    )

    expected = ate if slt_version == 0 else ate | slt

    assert efuse == expected & ETH_MASK, (
        f"Efuse mask {efuse:#06x} does not match fuses {expected & ETH_MASK:#06x}"
    )


def test_l2cpu_efuse_harvested(arc_chip_dut, asic_id):
    """
    Validates that TAG_EFUSE_HARVESTED_L2CPU matches the L2CPU clusters
    harvested by the ATE efuse, and that it never reports an enabled cluster.
    """
    L2CPU_MASK = 0xF

    arc_chip = pyluwen.detect_chips()[asic_id]
    enabled = read_telem(arc_chip, TAG_ENABLED_L2CPU)
    efuse = read_telem(arc_chip, TAG_EFUSE_HARVESTED_L2CPU)

    logger.info(
        f"L2CPU enabled: {enabled:#03x}, efuse harvested: {efuse:#03x}, "
        f"soft harvested: {L2CPU_MASK & ~(enabled | efuse):#03x}"
    )

    assert (efuse & ~L2CPU_MASK) == 0, "Efuse mask outside L2CPU clusters"
    assert (enabled & efuse) == 0, "Enabled cluster reported as efuse harvested"

    if not harvest_fuses_valid(arc_chip):
        assert efuse == 0, "Efuse harvesting reported for a part with invalid fuses"
        return

    ate = read_functional_efuse_field(
        arc_chip,
        FUSE_ATE_RISCV_L2_TEST_STATUS_START_BIT,
        FUSE_ATE_RISCV_L2_TEST_STATUS_END_BIT,
    )
    logger.info(f"ATE L2CPU fuse: {ate:#06x}")

    # ATE only fuses the first core bit of each 4-core cluster
    expected = 0
    for cluster in range(NUM_L2CPU_CLUSTERS):
        if ate & (1 << (cluster * 4)):
            expected |= 1 << cluster

    assert efuse == expected, (
        f"Efuse mask {efuse:#03x} does not match fuses {expected:#03x}"
    )


def test_aiclk(arc_chip_dut, asic_id):
    arc_chip = pyluwen.detect_chips()[asic_id]
    TARGET_AICLKS = [
        1350,  # Max value we rise to with GO_BUSY
        800,  # Value we settle to with GO_IDLE_LONG
        200,  # Minimum AICLK
    ]

    for clk in TARGET_AICLKS:
        arc_chip.arc_msg(TT_SMC_MSG_FORCE_AICLK, True, False, clk, 0, 1000)
        # Delay to allow AICLK to settle
        time.sleep(0.1)
        aiclk = arc_chip.arc_msg(TT_SMC_MSG_GET_AICLK)[0]
        assert aiclk == clk, f"Failed to set clock to {clk} MHz"
        logger.info(f"AICLK set to {aiclk} MHz successfully")


def _read_spi(chip, addr, size):
    buf = bytearray(size)
    chip.as_bh().spi_read(addr, buf)
    return bytes(buf)


def _reset_smc():
    # tt-smi will fail here since it checks for valid telemetry after reset,
    # we still need to run it to trigger the SMC reboot
    subprocess.run(["tt-smi", "-r"], capture_output=False, check=False)


def test_mcuboot(unlaunched_dut, asic_id, board_name):
    """
    Validates that the SMC falls back to the recovery image
    when the main image is not valid.

    Every ASIC on the card is staged. Both p300 ASICs boot from their own SPI,
    and tt-flash skips a card whose ASICs are not in the same state.
    """
    min_chips = _expected_chip_count(board_name)
    MCUBOOT_HEADER_ADDR = 0x29E000
    MCUBOOT_MAGIC = 0x96F3B83D
    ROM_HEADER_ADDR = 0x0
    # One SPI sector. The boot fs descriptor table runs to 0x3FC0, but erasing
    # its first sector is enough to make the bootrom fall over to the failover
    # descriptor at 0x4000.
    SPI_SECTOR_SIZE = 0x1000
    ERASED_BLOCK = bytes([0xFF] * SPI_SECTOR_SIZE)
    wait_arc_boot(asic_id, timeout=15, min_chips=min_chips)
    targets = pyluwen.detect_chips()
    # First, validate we are running the base image. A good way to check this is
    # to see that telemetry data is available
    for i, chip in enumerate(targets):
        try:
            chip.get_telemetry()
        except Exception as e:
            assert False, f"Failed to get telemetry data on chip {i}: {e}"
        # Check that the MCUBOOT header magic is present
        magic = int.from_bytes(_read_spi(chip, MCUBOOT_HEADER_ADDR, 4), "little")
        assert magic == MCUBOOT_MAGIC, (
            f"MCUBOOT magic not found at {MCUBOOT_HEADER_ADDR:#010x} on chip {i}"
        )
        logger.info("MCUBOOT magic found in main image header on chip %d", i)
    # Now, erase the header of the main image, so that the SMC will fall
    # back to the recovery image
    logger.info("Erasing main image header to trigger recovery fallback")
    for chip in targets:
        chip.as_bh().spi_write(MCUBOOT_HEADER_ADDR, ERASED_BLOCK)
    # Reset the SMC to trigger the fallback
    del targets  # Force re-detection of the chip
    _reset_smc()

    wait_arc_boot(asic_id, timeout=15, min_chips=min_chips)
    targets = pyluwen.detect_chips()
    # Validate that the SMC has booted into the recovery image
    for chip in targets:
        with pytest.raises(Exception):
            chip.get_telemetry()
    logger.info("SMC telemetry data not available, as expected in recovery mode")
    # Readback the ROM header. We will need it present to use tt-flash. The
    # two p300 ASICs describe different images, so each header has to go back
    # to the chip it came from.
    headers = {
        chip.get_pci_interface_id(): _read_spi(chip, ROM_HEADER_ADDR, SPI_SECTOR_SIZE)
        for chip in targets
    }
    # Erase the ROM header to make sure we can boot recovery from the failover
    # descriptor
    for chip in targets:
        chip.as_bh().spi_write(ROM_HEADER_ADDR, ERASED_BLOCK)
    logger.info("Erased ROM header to force failover boot from recovery image")
    # Reset the SMC to trigger the fallback. Note that we cannot check
    # the return code here since tt-smi will fail due to missing telemetry.
    del targets
    _reset_smc()

    wait_arc_boot(asic_id, timeout=15, min_chips=min_chips)
    targets = pyluwen.detect_chips()
    for chip in targets:
        with pytest.raises(Exception):
            chip.get_telemetry()
    logger.info(
        "SMC telemetry data not available, as expected in "
        "recovery mode booted from failover"
    )
    # Now, restore the ROM header so we can flash a good image
    for chip in targets:
        chip.as_bh().spi_write(ROM_HEADER_ADDR, headers[chip.get_pci_interface_id()])
    # Now, make sure we can flash a good image from recovery mode
    del targets
    unlaunched_dut.launch()

    wait_arc_boot(asic_id, timeout=60, min_chips=min_chips)
    targets = pyluwen.detect_chips()
    # Make sure we can get telemetry data again
    for i, chip in enumerate(targets):
        try:
            chip.get_telemetry()
        except Exception as e:
            assert False, (
                f"Failed to get telemetry data after recovery on chip {i}: {e}"
            )
        # Check that the MCUBOOT header magic is present again
        magic = int.from_bytes(_read_spi(chip, MCUBOOT_HEADER_ADDR, 4), "little")
        assert magic == MCUBOOT_MAGIC, (
            f"MCUBOOT magic not restored at {MCUBOOT_HEADER_ADDR:#010x} on chip {i}"
        )


def test_temperature_sensors(arc_chip_dut, asic_id):
    """
    Validates that the temperature sensor messages work and relay responses within reasonable bounds

    The message tested is READ_TS.
    The expectation is that the temperature returned is between 20 and 80
    """
    assert 0 == temperature_sensors_test(arc_chip_dut, asic_id)


def test_process_detectors(arc_chip_dut, asic_id):
    """
    Validates that the voltage monitor messages work and relay responses within reasonable bounds

    The message tested is READ_PD.
    The expectation is that the frequency returned is between 100 and 240
    """
    assert 0 == process_detectors_test(arc_chip_dut, asic_id), "test_pvt_msgs failed"


def test_voltage_monitors(arc_chip_dut, asic_id):
    """
    Validates that the voltage monitor messages work and relay responses within reasonable bounds

    The message tested is READ_VM.
    The expectation is that the voltage returned is between 0 and 1.
    """
    assert 0 == voltage_monitors_test(arc_chip_dut, asic_id), "test_pvt_msgs failed"


def test_pvt_comprehensive(arc_chip_dut, asic_id):
    """
    Validates that the PVT messages work and relay responses within reasonable bounds

    The messages tested are READ_TS, READ_PD, and READ_VM.
    The expectation is that the SMC response to these messages is 0.
    """
    assert 0 == pvt_comprehensive_test(arc_chip_dut, asic_id), "test_pvt_msgs failed"


def power_state_toggle_test(arc_chip_dut, asic_id, board_name):
    """
    Validates that toggling between high and low power states results in expected input power delta
    Returns 0 on success, 1 if input power delta is <= 70W after 4 polls.
    Galaxy, loudbox, and quietbox2 skip input power validation and always return 0.
    """
    expected_power_delta = 70
    settling_time = 0.5
    poll_attempts = 4
    arc_chip = pyluwen.detect_chips()[asic_id]
    skip_input_power = _skip_boards(board_name)

    try:
        logger.info("Setting power state to high")
        arc_chip.set_power_state("high")
    except Exception as e:
        logger.info(f"No driver support for power state IOCTL: {e}")
        pytest.skip("Driver does not support power state control")

    time.sleep(settling_time)  # Allow power state to stabilize

    # Measure input power in high power state
    if not skip_input_power:
        high_power = read_telem(arc_chip, TAG_INPUT_POWER)
        logger.info(f"High power state input power: {high_power}W")

    logger.info("Setting power state to low")
    arc_chip.set_power_state("low")

    if skip_input_power:
        time.sleep(settling_time)
        return 0

    for attempt in range(1, poll_attempts + 1):
        time.sleep(settling_time)
        low_power = read_telem(arc_chip, TAG_INPUT_POWER)
        power_delta = high_power - low_power
        logger.info(
            f"Poll {attempt}/{poll_attempts}: low power {low_power}W, "
            f"power delta {power_delta}W"
        )
        if power_delta > expected_power_delta:
            return 0
        msg = (
            f"Power delta ({power_delta}W) is not greater than {expected_power_delta}W"
        )
        if attempt < poll_attempts:
            logger.warning(msg)
        else:
            logger.error(msg)
            return 1


def test_power_state_toggle(arc_chip_dut, asic_id, board_name):
    """
    Validates that toggling between high and low power states results in an input power delta > 70W
    For galaxy, loudbox, and quietbox2, only validates power state setting functionality.
    """
    assert 0 == power_state_toggle_test(arc_chip_dut, asic_id, board_name), (
        "power_state_toggle_test failed"
    )


def test_eth_live_status(arc_chip_dut, asic_id):
    """
    Validates that the Ethernet live status reflects correct heartbeat status.

    Polls TAG_ETH_LIVE_STATUS every second until the heartbeat bitmask (lower 16
    bits) matches TAG_ENABLED_ETH. Fails if the condition is not met within 75 s.
    """
    # ETH FW can take up to 60 seconds to start its heartbeat.
    # How long we actually have to wait depends on the board type and
    # how long it has been since the ASIC was reset.
    # Running this test before eth_toggle_reset_* tests reduces the amount of waiting time.
    TIMEOUT_S = 75.0
    POLL_INTERVAL_S = 1.0

    arc_chip = pyluwen.detect_chips()[asic_id]
    eth_enabled = read_telem(arc_chip, TAG_ENABLED_ETH)
    start = time.monotonic()

    while True:
        elapsed = time.monotonic() - start
        eth_live_status = read_telem(arc_chip, TAG_ETH_LIVE_STATUS)
        heartbeat_status = eth_live_status & 0xFFFF

        logger.debug(
            f"[{elapsed:.1f}s] ETH enabled: {eth_enabled:#06x}, "
            f"heartbeat status: {heartbeat_status:#06x}"
        )

        if heartbeat_status == eth_enabled:
            logger.info(
                f"Heartbeat matched eth_enabled after {elapsed:.1f}s "
                f"({heartbeat_status:#06x})"
            )
            return

        if elapsed >= TIMEOUT_S:
            pytest.fail(
                f"Heartbeat status {heartbeat_status:#06x} did not match "
                f"eth_enabled {eth_enabled:#06x} within {TIMEOUT_S:.0f}s"
            )

        time.sleep(POLL_INTERVAL_S)


def send_eth_toggle_reset(arc_chip, eth_inst_mask, no_fw_reload=False, timeout=None):
    """Send TT_SMC_MSG_TOGGLE_ETH_RESET (eth_tile_reset_rqst).

    eth_inst_mask: bit N selects ETH instance N.
    no_fw_reload: when True, sets data[2] bit 0 to skip SPI FW reload and ReleaseEthReset.
    """
    msg = [
        TT_SMC_MSG_TOGGLE_ETH_RESET,
        eth_inst_mask,
        1 if no_fw_reload else 0,
        0,
        0,
        0,
        0,
        0,
    ]
    if timeout is not None:
        return arc_chip.as_bh().arc_msg_buf(msg, timeout=timeout)
    return arc_chip.as_bh().arc_msg_buf(msg)


def eth_id_to_noc0_coords(eth_inst) -> tuple[int, int]:
    PHYS_X_TO_NOC0 = [0, 1, 16, 2, 15, 3, 14, 4, 13, 5, 12, 6, 11, 7, 10, 8, 9]

    x = PHYS_X_TO_NOC0[eth_inst + 1]
    y = 1  # All ETH tiles are on the same row

    return x, y


def set_eth_scratch_pre_reset(arc_chip, eth_inst_mask):
    """
    Write a sentinel value to the scratch register for the given ETH instances.
    This is used to verify that the ETH tile was reset.
    Avoid writing to harvested ETH tiles, since that will hang the NOC.
    """
    for eth_inst in range(NUM_ETH):
        if not (1 << eth_inst) & eth_inst_mask:
            continue

        x, y = eth_id_to_noc0_coords(eth_inst)
        arc_chip.noc_write32(
            noc_id=0, x=x, y=y, addr=TRISC0_RESET_PC_ADDR, data=0xA5A5A5A5
        )


def check_eth_scratch_post_reset(arc_chip, eth_inst_mask):
    """
    Verify that the scratch register for the given ETH instances was cleared after reset.
    Avoid reading from harvested ETH tiles, since that will hang the NOC.
    """
    for eth_inst in range(NUM_ETH):
        if not (1 << eth_inst) & eth_inst_mask:
            continue

        x, y = eth_id_to_noc0_coords(eth_inst)
        scratch = arc_chip.noc_read32(noc_id=0, x=x, y=y, addr=TRISC0_RESET_PC_ADDR)
        assert scratch == 0, f"ETH {eth_inst} scratch register not cleared after reset"


def test_eth_toggle_reset_invalid_mask(arc_chip_dut, asic_id):
    """Reject ETH reset bitmask with bits outside the supported instance range."""
    arc_chip = pyluwen.detect_chips()[asic_id]
    bad_mask = 1 << 15
    response = send_eth_toggle_reset(arc_chip, bad_mask)
    assert response[0] != 0, "expected non-zero exit for invalid ETH instance mask"
    assert response[1] == ETH_RESET_ERR_INVALID_MASK, (
        f"expected ETH_RESET_ERR_INVALID_MASK ({ETH_RESET_ERR_INVALID_MASK}), got {response[1]}"
    )


def test_eth_toggle_reset_noop_mask(arc_chip_dut, asic_id):
    """Zero bitmask is a no-op and must return success."""
    arc_chip = pyluwen.detect_chips()[asic_id]
    response = send_eth_toggle_reset(arc_chip, 0)
    assert response[0] == 0, (
        f"expected success, got status={response[0]} detail={response[1]}"
    )
    assert response[1] == 0


def test_eth_toggle_reset_individual(arc_chip_dut, asic_id):
    """Reset all individual ETH instances."""
    arc_chip = pyluwen.detect_chips()[asic_id]
    eth_enabled = arc_chip.get_telemetry().enabled_eth

    logger.info("Individually reset each ETH instance without SPI FW reload")
    for eth_inst in range(NUM_ETH):
        set_eth_scratch_pre_reset(arc_chip, (1 << eth_inst) & eth_enabled)
        response = send_eth_toggle_reset(arc_chip, 1 << eth_inst, no_fw_reload=True)
        assert response[0] == 0, (
            f"ETH {eth_inst}: expected success, got status={response[0]} detail={response[1]}"
        )
        assert response[1] == (1 << eth_inst) & eth_enabled
        check_eth_scratch_post_reset(arc_chip, (1 << eth_inst) & eth_enabled)

    logger.info("Individually reset each ETH instance with SPI FW reload")
    for eth_inst in range(NUM_ETH):
        set_eth_scratch_pre_reset(arc_chip, (1 << eth_inst) & eth_enabled)
        response = send_eth_toggle_reset(arc_chip, 1 << eth_inst)
        assert response[0] == 0, (
            f"ETH {eth_inst}: expected success, got status={response[0]} detail={response[1]}"
        )
        assert response[1] == (1 << eth_inst) & eth_enabled
        check_eth_scratch_post_reset(arc_chip, (1 << eth_inst) & eth_enabled)


def test_eth_toggle_reset_all(arc_chip_dut, asic_id):
    """Reset all ETH instances"""
    arc_chip = pyluwen.detect_chips()[asic_id]
    eth_enabled = arc_chip.get_telemetry().enabled_eth
    logger.info("Reset all ETH instances without SPI FW reload")
    set_eth_scratch_pre_reset(arc_chip, ((1 << NUM_ETH) - 1) & eth_enabled)
    response = send_eth_toggle_reset(arc_chip, (1 << NUM_ETH) - 1, no_fw_reload=True)
    assert response[0] == 0, (
        f"expected success, got status={response[0]} detail={response[1]}"
    )
    assert response[1] == eth_enabled
    check_eth_scratch_post_reset(arc_chip, ((1 << NUM_ETH) - 1) & eth_enabled)

    logger.info("Reset all ETH instances with SPI FW reload")
    set_eth_scratch_pre_reset(arc_chip, ((1 << NUM_ETH) - 1) & eth_enabled)
    response = send_eth_toggle_reset(arc_chip, (1 << NUM_ETH) - 1)
    assert response[0] == 0, (
        f"expected success, got status={response[0]} detail={response[1]}"
    )
    assert response[1] == eth_enabled
    check_eth_scratch_post_reset(arc_chip, ((1 << NUM_ETH) - 1) & eth_enabled)


def test_gddr_reset(arc_chip_dut, asic_id):
    """
    Validates the GDDR reset message by toggling MRISC reset on each
    GDDR controller, verifying that BIST passes and TAG_GDDR_STATUS
    reflects the result.
    """

    NUM_GDDR = 8
    TAG_GDDR_STATUS = 22
    GDDR_RESET_ERR_HARVESTED = 2

    arc_chip = pyluwen.detect_chips()[asic_id]

    fail_count = 0
    for gddr_inst in range(NUM_GDDR):
        logger.info(f"Testing GDDR {gddr_inst} reset")

        response = arc_chip.as_bh().arc_msg_buf(
            [TT_SMC_MSG_TOGGLE_GDDR_RESET, gddr_inst, 0, 0, 0, 0, 0, 0]
        )

        status = response[0]
        detail = response[1]

        if status != 0 and detail != GDDR_RESET_ERR_HARVESTED:
            logger.error(f"GDDR {gddr_inst} reset failed with {detail}")
            fail_count += 1
        else:
            logger.info(f"GDDR {gddr_inst} reset passed")

        # Check GDDR telemetry
        if detail != GDDR_RESET_ERR_HARVESTED:
            time.sleep(0.2)
            gddr_status = read_telem(arc_chip, TAG_GDDR_STATUS)
            bist_complete = (gddr_status >> (16 + gddr_inst * 2)) & 1
            bist_failed = (gddr_status >> (17 + gddr_inst * 2)) & 1

            logger.info(f"GDDR {gddr_inst} TAG_GDDR_STATUS=0x{gddr_status:08x} ")

            assert bist_complete == 1, (
                f"GDDR {gddr_inst} BIST complete bit not set in TAG_GDDR_STATUS "
                f"(0x{gddr_status:08x})"
            )

            if status == 0:
                assert bist_failed == 0, (
                    f"GDDR {gddr_inst} BIST failed bit set despite successful reset in "
                    f"TAG_GDDR_STATUS (0x{gddr_status:08x})"
                )
            else:
                assert bist_failed == 1, (
                    f"GDDR {gddr_inst} BIST failed bit not set despite failed reset in "
                    f"TAG_GDDR_STATUS (0x{gddr_status:08x})"
                )

    assert fail_count == 0, f"{fail_count} non-harvested GDDR instances failed reset"


def test_set_vcore_power_limit(arc_chip_dut, asic_id):
    """
    Validates that the SET_VCORE power_LIMIT message works

    Sets a VCORE power limit of 75 W, since that should be lower than the default on all boards.
    Verifies through telemetry that the VCORE power limit was set correctly.
    Verifies that the VCORE power limit can be restored to the default value.

    Note that this test currently still works even if the VCORE power throttler is disabled.
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    orig_vcore_power_limit = arc_chip.get_telemetry().tdp_limit_max
    logger.info(f"Original VCORE power limit: {orig_vcore_power_limit}")

    # Set VCORE power limit to 75 watts
    NEW_VCORE_POWER_LIMIT = 75

    response = arc_chip.as_bh().arc_msg_buf(
        [TT_SMC_MSG_SET_VCORE_POWER_LIMIT, NEW_VCORE_POWER_LIMIT, 0, 0, 0, 0, 0, 0]
    )
    assert response[0] == 0, (
        f"Failed to set VCORE power limit to {NEW_VCORE_POWER_LIMIT} watts"
    )

    vcore_power_limit = arc_chip.get_telemetry().tdp_limit_max
    logger.info(f"New VCORE power limit: {vcore_power_limit}")

    assert vcore_power_limit == NEW_VCORE_POWER_LIMIT, (
        f"VCORE power limit not set to {NEW_VCORE_POWER_LIMIT} watts"
    )

    # Set VCORE power limit to default
    response = arc_chip.as_bh().arc_msg_buf(
        [TT_SMC_MSG_SET_VCORE_POWER_LIMIT, 0, 1, 0, 0, 0, 0, 0]
    )
    assert response[0] == 0, "Failed to restore default VCORE power limit"

    vcore_power_limit = arc_chip.get_telemetry().tdp_limit_max
    logger.info(f"Default VCORE power limit: {vcore_power_limit}")

    assert vcore_power_limit == orig_vcore_power_limit, (
        f"VCORE power limit not restored to {orig_vcore_power_limit} watts"
    )


def test_set_asic_host_fmax(arc_chip_dut, asic_id):
    """
    Validates that the SET_ASIC_HOST_FMAX message works.

    Sets a host fmax of 1000 MHz, which should be within the valid range
    [AICLK_FMAX_MIN=800, AICLK_FMAX_MAX=1400] on all boards.
    Verifies through telemetry (TAG_HOST_AICLK_LIMIT) that the limit was applied.
    Verifies that the limit can be restored to default (disabled).
    Verifies that out-of-range values are rejected.
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    NEW_HOST_FMAX = 1000  # MHz

    # Positive case: set a valid host fmax
    response = arc_chip.as_bh().arc_msg_buf(
        [TT_SMC_MSG_SET_ASIC_HOST_FMAX, NEW_HOST_FMAX, 0, 0, 0, 0, 0, 0]
    )
    assert response[0] == 0, f"Failed to set host fmax to {NEW_HOST_FMAX} MHz"

    host_fmax = read_telem(arc_chip, TAG_HOST_AICLK_LIMIT)
    logger.info(f"Host fmax telemetry: {host_fmax}")
    assert host_fmax == NEW_HOST_FMAX, (
        f"TAG_HOST_AICLK_LIMIT ({host_fmax}) not set to {NEW_HOST_FMAX} MHz"
    )

    # Positive case: restore default (disables the arbiter)
    response = arc_chip.as_bh().arc_msg_buf(
        [TT_SMC_MSG_SET_ASIC_HOST_FMAX, 0, 1, 0, 0, 0, 0, 0]
    )
    assert response[0] == 0, "Failed to restore default host fmax"

    host_fmax = read_telem(arc_chip, TAG_HOST_AICLK_LIMIT)
    logger.info(f"Host fmax after restore: {host_fmax}")
    assert host_fmax == 0, (
        f"TAG_HOST_AICLK_LIMIT ({host_fmax}) should be 0 after restore_default"
    )

    # Negative case: value too high
    response = arc_chip.as_bh().arc_msg_buf(
        [TT_SMC_MSG_SET_ASIC_HOST_FMAX, 9999, 0, 0, 0, 0, 0, 0]
    )
    assert response[0] != 0, "Expected error for out-of-range fmax (too high)"

    # Negative case: value too low
    response = arc_chip.as_bh().arc_msg_buf(
        [TT_SMC_MSG_SET_ASIC_HOST_FMAX, 100, 0, 0, 0, 0, 0, 0]
    )
    assert response[0] != 0, "Expected error for out-of-range fmax (too low)"


def test_set_characterisation_host_fmin(arc_chip_dut, asic_id):
    """
    Validates that the SET_HOST_REQUESTED_FMIN characterization message works.

    Sets a host fmin of 600 MHz, which should be within the valid range
    [AICLK_FMIN_MIN=200, AICLK_FMIN_MAX=1400] on all boards.
    Verifies that the request succeeds.
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    NEW_HOST_FMIN = 600  # MHz

    # Positive case: set a valid host fmin
    response = arc_chip.as_bh().arc_msg_buf(
        [
            TT_SMC_MSG_CHARACTERISATION | TT_SUB_MSG_SET_HOST_REQUESTED_FMIN << 8,
            NEW_HOST_FMIN,
            0,
            0,
            0,
            0,
            0,
            0,
        ]
    )
    assert response[0] == 0, f"Failed to set host fmin to {NEW_HOST_FMIN} MHz"
    logger.info(f"Successfully set host fmin to {NEW_HOST_FMIN} MHz")


def test_restore_characterisation_host_fmin(arc_chip_dut, asic_id):
    """
    Validates that restoring default (disabling) the host fmin floor works.

    Uses the restore mechanism (value=1) to disable the host-requested
    minimum frequency floor.
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    # Positive case: restore default (disables the fmin floor)
    response = arc_chip.as_bh().arc_msg_buf(
        [
            TT_SMC_MSG_CHARACTERISATION | TT_SUB_MSG_SET_HOST_REQUESTED_FMIN << 8,
            1,
            0,
            0,
            0,
            0,
            0,
            0,
        ]
    )
    assert response[0] == 0, "Failed to restore default host fmin"
    logger.info("Successfully restored default host fmin (disabled)")


def test_characterisation_host_fmin_out_of_range(arc_chip_dut, asic_id):
    """
    Validates that out-of-range fmin values are rejected.

    Checks boundaries:
    - Value too high (9999 MHz > 1400): expect error
    - Value too low (100 MHz < 200): expect error
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    # Negative case: value too high
    response = arc_chip.as_bh().arc_msg_buf(
        [
            TT_SMC_MSG_CHARACTERISATION,
            TT_SUB_MSG_SET_HOST_REQUESTED_FMIN,
            0,
            0,
            9999,
            0,
            0,
            0,
        ]
    )
    assert response[0] != 0, "Expected error for out-of-range fmin (too high)"
    logger.info("Correctly rejected fmin value 9999 (too high)")

    # Negative case: value too low
    response = arc_chip.as_bh().arc_msg_buf(
        [
            TT_SMC_MSG_CHARACTERISATION,
            TT_SUB_MSG_SET_HOST_REQUESTED_FMIN,
            0,
            0,
            100,
            0,
            0,
            0,
        ]
    )
    assert response[0] != 0, "Expected error for out-of-range fmin (too low)"
    logger.info("Correctly rejected fmin value 100 (too low)")


def test_characterisation_kernel_throttler(arc_chip_dut, asic_id):
    """
    Validates the runtime kernel-throttler-at-AICLK-floor characterization messages.

    TAG_KERNEL_THROTTLER telemetry encodes the active config:
    - bit 0: feature enabled
    - bits [31:16]: stop-NOPs frequency in MHz
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    baseline = read_telem(arc_chip, TAG_KERNEL_THROTTLER)
    logger.info(f"Baseline TAG_KERNEL_THROTTLER: 0x{baseline:08x}")

    def set_enabled(value):
        return arc_chip.as_bh().arc_msg_buf(
            [
                TT_SMC_MSG_CHARACTERISATION
                | TT_SUB_MSG_SET_KERNEL_THROTTLER_ENABLED << 8,
                value,
                0,
                0,
                0,
                0,
                0,
                0,
            ]
        )

    def set_stop_freq(value):
        return arc_chip.as_bh().arc_msg_buf(
            [
                TT_SMC_MSG_CHARACTERISATION
                | TT_SUB_MSG_SET_KERNEL_THROTTLER_STOP_NOPS_FREQ << 8,
                value,
                0,
                0,
                0,
                0,
                0,
                0,
            ]
        )

    # Enable the feature at runtime.
    response = set_enabled(1)
    assert response[0] == 0, "Failed to enable kernel throttler at floor"
    time.sleep(0.2)
    assert read_telem(arc_chip, TAG_KERNEL_THROTTLER) & 1 == 1, (
        "TAG_KERNEL_THROTTLER enabled bit not set after enable"
    )

    # Set a runtime stop frequency within [AICLK_FMIN_MIN=200, AICLK_FMIN_MAX=1400].
    NEW_STOP_FREQ = 800
    response = set_stop_freq(NEW_STOP_FREQ)
    assert response[0] == 0, f"Failed to set stop freq to {NEW_STOP_FREQ} MHz"
    time.sleep(0.2)
    measured = read_telem(arc_chip, TAG_KERNEL_THROTTLER)
    assert (measured >> 16) & 0xFFFF == NEW_STOP_FREQ, (
        f"TAG_KERNEL_THROTTLER stop freq ({(measured >> 16) & 0xFFFF}) "
        f"not set to {NEW_STOP_FREQ} MHz"
    )

    # Out-of-range stop frequencies are rejected.
    assert set_stop_freq(9999)[0] != 0, (
        "Expected error for out-of-range stop freq (too high)"
    )
    assert set_stop_freq(100)[0] != 0, (
        "Expected error for out-of-range stop freq (too low)"
    )

    # Restore the fwtable default stop frequency (value 0).
    response = set_stop_freq(0)
    assert response[0] == 0, "Failed to restore default stop freq"

    # Invalid enable value is rejected.
    assert set_enabled(2)[0] != 0, "Expected error for invalid enable value"

    # Disable the feature again.
    response = set_enabled(0)
    assert response[0] == 0, "Failed to disable kernel throttler at floor"
    time.sleep(0.2)
    assert read_telem(arc_chip, TAG_KERNEL_THROTTLER) & 1 == 0, (
        "TAG_KERNEL_THROTTLER enabled bit still set after disable"
    )

    # Restore the baseline configuration.
    set_enabled(baseline & 1)
    set_stop_freq((baseline >> 16) & 0xFFFF)


def test_bindesc(arc_chip_dut, asic_id):
    """
    Validates that the version descriptor matches what is running on
    the SMC
    """
    arc_chip = pyluwen.detect_chips()[asic_id]
    smc_bin = arc_chip_dut.device_config.app_build_dir / "zephyr/zephyr.bin"
    smc_version = get_ttzp_version.get_ttzp_version_u32(
        SCRIPT_DIR.parents[2] / "app/smc/VERSION"
    )
    logger.info(f"Expected SMC version from file: 0x{smc_version:08x}")
    # Read version from running FW telemetry
    cmfw_version = read_telem(arc_chip, TAG_CM_FW_VERSION)
    assert cmfw_version == smc_version, (
        f"CMFW version mismatch: telemetry 0x{cmfw_version:08x} != expected 0x{smc_version:08x}"
    )
    logger.info(f"CMFW version from telemetry: 0x{cmfw_version:08x}")
    # Read version from bindesc
    output = subprocess.run(
        f"west bindesc dump {smc_bin}".split(),
        capture_output=True,
        text=True,
        check=True,
    )
    # Search stdout for the line formatted as APP_VERSION_STRING: "0.0.0"
    match = re.search(r"v(\d+)\.(\d+)\.(\d+)-.*", output.stdout)
    assert match, "Failed to find version string in bindesc output"
    major, minor, patch = map(int, match.groups())
    bindesc_version = (major << 24) | (minor << 16) | (patch << 8)
    assert bindesc_version == smc_version, (
        f"Bindesc version mismatch: 0x{bindesc_version:08x} != expected 0x{smc_version:08x}"
    )
    logger.info(f"Bindesc version: 0x{bindesc_version:08x}")


def test_heartbeat_telemetry(arc_chip_dut, asic_id):
    """
    Polls the heartbeat telemetry every 100ms and verifies that it's incrementing.
    Runs for 2 seconds to collect multiple heartbeat samples.
    """
    arc_chip = pyluwen.detect_chips()[asic_id]

    # Collect heartbeat samples every 100ms
    heartbeat_samples = []
    poll_interval = 0.1  # 100ms in seconds
    duration = 2.0  # 2 seconds total
    end_time = time.time() + duration

    logger.info("Starting heartbeat telemetry polling (100ms intervals for 2 seconds)")

    while time.time() < end_time:
        telemetry = arc_chip.get_telemetry()
        heartbeat = telemetry.timer_heartbeat
        heartbeat_samples.append(heartbeat)
        logger.info(f"Heartbeat: {heartbeat}")
        time.sleep(poll_interval)

    # Verify we collected samples
    assert len(heartbeat_samples) > 0, "No heartbeat samples collected"
    logger.info(f"Collected {len(heartbeat_samples)} heartbeat samples")

    # Verify heartbeat is incrementing
    prev_heartbeat = heartbeat_samples[0]
    for i, heartbeat in enumerate(heartbeat_samples[1:], 1):
        assert heartbeat > prev_heartbeat, (
            f"Heartbeat did not increment: sample {i - 1} ({prev_heartbeat}) >= sample {i} ({heartbeat})"
        )
        prev_heartbeat = heartbeat

    logger.info(
        f"Heartbeat telemetry incrementing correctly: {heartbeat_samples[0]} -> {heartbeat_samples[-1]}"
    )
