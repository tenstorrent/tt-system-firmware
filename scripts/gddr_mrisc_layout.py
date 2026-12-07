# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

"""
Reference model of the Blackhole MRISC port layouts and their telemetry

Mirrors kGddrY, GetGddrNocCoords and GetGddrTranslatedSlot in
lib/tenstorrent/bh_arc, and get_gddr_mrisc_noc2axi_port in gddr.c. Gives the
expected TAG_GDDR_MRISC_NOC2AXI_PORT and TAG_GDDR_MRISC_TRANSLATED_ROW words
for a harvesting state.
"""

NUM_GDDR = 8
GDDR_PER_COLUMN = NUM_GDDR // 2
NUM_PORTS = 3

TAG_GDDR_STATUS = 22
TAG_ENABLED_GDDR = 36
TAG_NOC_TRANSLATION = 40
TAG_GDDR_MRISC_NOC2AXI_PORT = 72
TAG_GDDR_MRISC_TRANSLATED_ROW = 93

# FwTable.DramTable.MriscPortLayout
LEGACY = 0
HARVEST_UNIFORM = 1

LEGACY_PORT = (0, 1, 1, 1, 0, 0, 0, 0)
# MRISC row per translated slot for HARVEST_UNIFORM, [col][slot], col 0 is X=17
UNIFORM_ROW = ((2, 0, 2, 0), (0, 2, 0, 2))
UNIFORM_TRANSLATED_ROW = 0xF0200202


def board_layout(board_name: str | None) -> int:
    """The board's fw_table dram_table.mrisc_port_layout"""
    board = (board_name or "").lower().replace("-", "_")
    return HARVEST_UNIFORM if "galaxy_cf" in board else LEGACY


def bad_gddr(enabled: int) -> int | None:
    """Lowest disabled GDDR, which NOC translation is built around"""
    for gddr in range(NUM_GDDR):
        if not enabled & (1 << gddr):
            return gddr
    return None


def translated_slot(gddr: int, bad: int | None) -> tuple[int, int]:
    """(col, slot) of a GDDR under NOC translation; col 0 is X=17"""
    west_at_17 = bad is None or bad >= GDDR_PER_COLUMN
    col = 0 if (gddr < GDDR_PER_COLUMN) == west_at_17 else 1
    order = list(range(GDDR_PER_COLUMN))
    if bad is not None:
        order.remove(bad % GDDR_PER_COLUMN)
        order.append(bad % GDDR_PER_COLUMN)
    return col, order.index(gddr % GDDR_PER_COLUMN)


def port_to_row(gddr: int, port: int) -> int:
    """Row within a translated slot of a GDDR port; also converts row to port"""
    return port if gddr < GDDR_PER_COLUMN else NUM_PORTS - 1 - port


def mrisc_ports(enabled: int, layout: int, translation: bool = True) -> list[int]:
    """MRISC port of each GDDR, as the firmware chooses it"""
    disabled = NUM_GDDR - bin(enabled & ((1 << NUM_GDDR) - 1)).count("1")
    if layout != HARVEST_UNIFORM or not translation or disabled > 1:
        return list(LEGACY_PORT)
    bad = bad_gddr(enabled)
    ports = []
    for gddr in range(NUM_GDDR):
        col, slot = translated_slot(gddr, bad)
        ports.append(port_to_row(gddr, UNIFORM_ROW[col][slot]))
    return ports


def telemetry_words(
    enabled: int, layout: int, translation: bool = True
) -> tuple[int, int]:
    """Expected (TAG_GDDR_MRISC_NOC2AXI_PORT, TAG_GDDR_MRISC_TRANSLATED_ROW)"""
    ports = mrisc_ports(enabled, layout, translation)
    bad = bad_gddr(enabled)
    tag_ports = 0
    tag_rows = 0xFFFFFFFF
    for gddr in range(NUM_GDDR):
        if not enabled & (1 << gddr):
            tag_ports |= 0xF << (4 * gddr)
            continue
        tag_ports |= ports[gddr] << (4 * gddr)
        if translation:
            col, slot = translated_slot(gddr, bad)
            shift = 4 * (GDDR_PER_COLUMN * col + slot)
            tag_rows &= ~(0xF << shift)
            tag_rows |= port_to_row(gddr, ports[gddr]) << shift
    return tag_ports, tag_rows
