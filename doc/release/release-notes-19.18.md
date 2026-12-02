# v19.18.0

> This is a working draft for the up-coming 19.18.0 release.

We are pleased to announce the release of TT System Firmware version 19.18.0 🥳🎉.

Major enhancements with this release include:

## What's Changed

## Wormhole

## Blackhole

### DDR

- Add `dram_table.mrisc_port_layout` to the firmware table, also settable through ccfgovr. `HARVEST_UNIFORM` chooses each GDDR's MRISC FW port from the translated slot it lands in, so that on chips with at most one GDDR harvested, MRISC FW is at the same translated coordinates whichever GDDR, if any, is harvested. NOC translation itself is unchanged. The default, `LEGACY`, keeps a fixed port per GDDR.
- Galaxy CF uses `HARVEST_UNIFORM`. All other boards, including P100A, use `LEGACY`.

### Telemetry

- Add `TAG_GDDR_MRISC_TRANSLATED_ROW` (93): the row of the MRISC FW port within each translated GDDR slot, one nibble per slot. With `HARVEST_UNIFORM` it is `0xF0200202` with one GDDR harvested and `0x20200202` with none.

## Grendel

<!-- Subsections can break down improvements by (area or board) -->
<!-- UL PCIe -->
<!-- UL DDR -->
<!-- UL Ethernet -->
<!-- UL Telemetry -->
<!-- UL Debug / Developer Features -->
<!-- UL Drivers -->
<!-- UL Libraries -->

<!-- Performance Improvements, if applicable -->
<!-- New and Experimental Features, if applicable -->
<!-- External Project Collaboration Efforts, if applicable -->
<!-- Stability Improvements, if applicable -->
<!-- Security vulnerabilities fixed? -->
<!-- API Changes, if applicable -->
<!-- Removed APIs, H3 Deprecated APIs, H3 New APIs, if applicable -->
<!-- New Samples, if applicable -->
<!-- Other Notable Changes, if applicable -->
<!-- New Boards, if applicable -->

## Migration guide

An overview of required and recommended changes to make when migrating from the previous v19.17.0 release can be found in [19.18 Migration Guide](https://github.com/tenstorrent/tt-system-firmware/tree/main/doc/release/migration-guide-19.18.md).

## Full ChangeLog

The full ChangeLog from the previous v19.17.0 release can be found at the link below.

https://github.com/tenstorrent/tt-system-firmware/compare/v19.17.0...v19.18.0
