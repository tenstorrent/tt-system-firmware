# v19.18.0

> This is a working draft for the up-coming 19.18.0 release.

We are pleased to announce the release of TT System Firmware version 19.18.0 🥳🎉.

Major enhancements with this release include:

## What's Changed

## Wormhole

## Blackhole

### PCIe

- Advertise 2 MSI vectors. Vector 1 is for HDMA completions, which the host driver owns; firmware sends its own MSIs on vector 0 only.
- Set HDMA channel 0's PF_DEPTH to 7 for the read and write engines. Channel 0's value applies to every channel, so channels 0 and 1 get 8 prefetch entries each and channels 2 to 7 are unusable. Firmware's DMA messages stay on channel 0; channel 1 is left to the host driver.

### DDR

- Add `dram_table.mrisc_port_layout` to the firmware table, also settable through ccfgovr. `HARVEST_UNIFORM` chooses each GDDR's MRISC FW port from the translated slot it lands in, so that on chips with at most one GDDR harvested, MRISC FW is at the same translated coordinates whichever GDDR, if any, is harvested. NOC translation itself is unchanged. The default, `LEGACY`, keeps a fixed port per GDDR.
- Galaxy CF uses `HARVEST_UNIFORM`. All other boards, including P100A, use `LEGACY`.

### Telemetry

- Report the HDMA change in telemetry: bit 3 (`hdma_host_channel_1`) of `TAG_FW_CAPABILITIES_0` and `TAG_FW_ACTIVE_CONFIG_0`.
- Add the `TAG_EFUSE_HARVESTED_TENSIX_COL` (95) telemetry entry, a bitmap of the Tensix columns harvested by efuse.
- Add the `TAG_EFUSE_HARVESTED_GDDR` (96) telemetry entry, a bitmap of the GDDR instances harvested by efuse.
- Add the `TAG_EFUSE_HARVESTED_ETH` (97) telemetry entry, a bitmap of the Ethernet instances harvested by efuse.
- Add the `TAG_EFUSE_HARVESTED_L2CPU` (98) telemetry entry, a bitmap of the L2CPU clusters harvested by efuse.
- Add `TAG_GDDR_MRISC_TRANSLATED_ROW` (87): the row of the MRISC FW port within each translated GDDR slot, one nibble per slot. With `HARVEST_UNIFORM` it is `0xF0200202` with one GDDR harvested and `0x20200202` with none.
- Report GDDR instances whose MRISC is not servicing its mailbox in telemetry at `TAG_GDDR_MRISC_UNRESPONSIVE` (tag 99), one bit per instance. A set bit means that instance has stopped following power state changes and the chip needs a reset.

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
