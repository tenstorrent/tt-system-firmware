# 19.18.0

## Migration Guide

> This is a working draft for the up-coming 19.18.0 release.

This document lists recommended and required changes for those migrating from the previous v19.17.0 firmware release to the new 19.18.0 firmware release.

## Required: HDMA channels and MSI vectors

Firmware now advertises 2 MSI vectors instead of 1 and sets the HDMA channel 0 `PF_DEPTH` to 7. This applies to every channel, so only channels 0 and 1 are usable.

- Firmware keeps its own DMA messages on channel 0 and sends its MSIs on vector 0 only.
- The host driver owns channel 1 and MSI vector 1 for its HDMA completions.
- Detect this with bit 3 (`hdma_host_channel_1`) of `TAG_FW_CAPABILITIES_0` and `TAG_FW_ACTIVE_CONFIG_0`.

## Galaxy

- **Idle power:** GDDR PHY powerdown is enabled again on Galaxy. This undoes the v19.17.1 workaround, so the 1.6 kW increase in idle power noted in the v19.17.1 release notes no longer applies.
- **TDP ceiling:** The default `chip_limits.max_vcore_power_limit` (formerly `max_tdp_limit`) on all Galaxy board revisions is now 180 W (was 200 W). The default `vcore_power_limit` is unchanged. If you relied on the 200 W ceiling, raise it per board with `bh-mod`, which rejects values above 200 W.

### Galaxy CF needs a tt-metal that supports the harvested DRAM layout

Galaxy CF now places each GDDR's NOC 0 endpoint (where MRISC FW runs) on a port chosen from the GDDR's translated position (`dram_table.mrisc_port_layout = HARVEST_UNIFORM`), and `TAG_GDDR_MRISC_NOC2AXI_PORT` reports the new ports, e.g. `0x2020F020` with GDDR 3 harvested or `0x02020202` with none. It needs a tt-metal that supports this layout (in progress in tenstorrent/tt-metal#66494). tt-metal with the endpoint check from tenstorrent/tt-metal#56272 refuses these values; older tt-metal would overwrite MRISC FW.

With NOC translation, every Galaxy CF chip has the same DRAM endpoints:

| Bank | NOC 0 (MRISC FW) | NOC 1 | Unused |
| --- | --- | --- | --- |
| 0 | (17, 14) | (17, 12) | (17, 13) |
| 1 | (17, 15) | (17, 17) | (17, 16) |
| 2 | (17, 20) | (17, 18) | (17, 19) |
| 3 | (17, 21) | (17, 23) | (17, 22) |
| 4 | (18, 12) | (18, 14) | (18, 13) |
| 5 | (18, 17) | (18, 15) | (18, 16) |
| 6 | (18, 18) | (18, 20) | (18, 19) |
| 7\* | (18, 23) | (18, 21) | (18, 22) |

\* Bank 7 exists only when no GDDR is harvested.

`TAG_GDDR_MRISC_TRANSLATED_ROW` gives the NOC 0 row of each translated slot on any board, without GDDR instance numbers. Other boards use `LEGACY`.

## Recommended: GDDR MRISC endpoints

MRISC FW moved to new NOC 0 endpoints on every board: the noc2axi ports for GDDR 0 to 7 are now `{0, 1, 1, 1, 0, 0, 0, 0}` (previously GDDR 0 on port 2, the rest on port 0). Read `TAG_GDDR_MRISC_NOC2AXI_PORT` (72), or `TAG_GDDR_MRISC_TRANSLATED_ROW` (87) for translated coordinates, rather than hardcoding.

## Required for source-level users: TDP renamed to VCORE power

Every "TDP" name in the SMC firmware is now "VCORE power". Wire values are unchanged, so existing hosts keep working, but code that uses the names must update:

- `TAG_TDP` is `TAG_VCORE_POWER` (7) and `TAG_TDP_LIMIT_MAX` is `TAG_VCORE_POWER_LIMIT_MAX` (64).
- `TT_SMC_MSG_SET_TDP_LIMIT` is `TT_SMC_MSG_SET_VCORE_POWER_LIMIT` (0x22).
- The firmware table fields `chip_limits.tdp_limit` and `max_tdp_limit` are `vcore_power_limit` and `max_vcore_power_limit`, with the same proto field numbers (5 and 16). Text-format `fw_table.txt` files and generated code need the new names.
- No deprecated aliases are kept. **`bh-mod` is unchanged: its path strings keep their existing spelling (`tdp_limit`, `max_tdp_limit`).** The `pyluwen` attribute names also keep their existing spelling.

## Recommended: Device event ring

Hosts adopting the device event ring (`TAG_EVENT_RING_ADDR`, 86) should note:

- Tile events carry a source kind in bits 15:12 of `source`, so a tile source is `0x1000 | x | (y << 6)` with translated NOC coordinates.
- Event types are split into ranges: `0x0000`-`0x0FFF` for ARC, `0x1000`-`0x1FFF` for tt-metal, and `0x8000` and above for the KMD. Ignore types you do not own.
- The test message at 0x91 is `TT_SMC_MSG_TEST_CMD`, with the submessage ID in byte 1. It was introduced during the 19.18 cycle and is not in v19.17.x.

## Recommended: Telemetry

- `TAG_COUNT` is now 101. Hosts that size buffers from `TAG_COUNT` should expect the larger table.
- The new regulator rail power tags (88-94) are in mW, while the existing GDDR IO power tags (73 and 74) are documented in W.
- `TAG_BOARD_ID_HIGH` and `TAG_BOARD_ID_LOW` come from the legacy board ID. Products with an extended board ID report it in `TAG_BOARD_ID_EXT_HIGH`, `TAG_BOARD_ID_EXT_MIDDLE` and `TAG_BOARD_ID_EXT_LOW` (83-85), flagged by bit 2 (`extended_board_id`) of `TAG_FW_CAPABILITIES_0`.
