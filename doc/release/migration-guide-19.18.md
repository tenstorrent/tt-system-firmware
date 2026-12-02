# 19.18.0

## Migration Guide

> This is a working draft for the up-coming 19.18.0 release.

This document lists recommended and required changes for those migrating from the previous v19.17.0 firmware release to the new 19.18.0 firmware release.

## Blackhole

### Galaxy CF needs a tt-metal that supports the harvested DRAM layout

Galaxy CF now loads MRISC FW, and so places each GDDR's NOC 0 endpoint, on a port chosen from the GDDR's translated position (`dram_table.mrisc_port_layout = HARVEST_UNIFORM`). `TAG_GDDR_MRISC_NOC2AXI_PORT` reports the new ports, for example `0x2020F020` with GDDR 3 harvested, or `0x02020202` with no GDDR harvested. Galaxy CF needs a tt-metal that supports this layout (in progress in tenstorrent/tt-metal#66494). Earlier tt-metal with the endpoint check from tenstorrent/tt-metal#56272 refuses these values; tt-metal from before that check would overwrite MRISC FW.

With NOC translation, every Galaxy CF chip then has the same DRAM endpoints:

| Bank | NOC 0 (MRISC FW) | NOC 1 | Unused |
| --- | --- | --- | --- |
| 0 | (17, 14) | (17, 12) | (17, 13) |
| 1 | (17, 15) | (17, 17) | (17, 16) |
| 2 | (17, 20) | (17, 18) | (17, 19) |
| 3 | (17, 21) | (17, 23) | (17, 22) |
| 4 | (18, 12) | (18, 14) | (18, 13) |
| 5 | (18, 17) | (18, 15) | (18, 16) |
| 6 | (18, 18) | (18, 20) | (18, 19) |

`TAG_GDDR_MRISC_TRANSLATED_ROW` gives the NOC 0 row of each translated GDDR slot on any board, without reference to GDDR instance numbers. Other boards use `LEGACY`.
