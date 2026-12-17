# v19.18.0

> This is a working draft for the up-coming 19.18.0 release.

We are pleased to announce the release of TT System Firmware version 19.18.0 🥳🎉.

Major enhancements with this release include:

- Device event ring: firmware can now tell the host asynchronously when something happens, starting with tile events
- Telemetry reporting for every board regulator rail and for efuse-harvested tiles
- GDDR MRISC 2.18 with 2D CA eye centering
- Galaxy 2 bring-up, including extended board ID support
- Harvest-independent DRAM endpoints on Galaxy CF
- Faster and more robust SPI flash transfers on Blackhole
- New Grendel `qsr1a1` BL1 and BL0p5 images

## What's Changed

- DMC: PLDM for Firmware Update (DSP0267) firmware device, writing the application image to the
  MCUboot secondary slot; enabled per board with a `tenstorrent,pldm-fw-update` devicetree node.

## Wormhole

## Blackhole

### PCIe

- Advertise 2 MSI vectors. Vector 1 is for host-owned HDMA completions; firmware sends its own MSIs on vector 0 only.
- Set HDMA channel 0's `PF_DEPTH` to 7, which applies to every channel: channels 0 and 1 get 8 prefetch entries each and channels 2 to 7 are unusable. Firmware DMA stays on channel 0; channel 1 is left to the host driver.
- Add an ISR-safe host doorbell MSI.

### Device Events

- Add a 64-entry device event ring in CSM, published through `TAG_EVENT_RING_ADDR` (86). Firmware appends 32-byte records and rings the host doorbell; the host reads up to the write pointer and writes the read pointer back. Firmware never waits: when the ring is full the new record is dropped and counted as an overflow.
- Forward Tensix, Ethernet and GDDR tile events to the ring through PMM, with the tile's translated NOC coordinates as the source. This needs NOC translation; without it (e.g. in cable-fault mode) only ARC raises events.
- Report the feature in telemetry: bit 4 (`device_events`) of `TAG_FW_CAPABILITIES_0`, and of `TAG_FW_ACTIVE_CONFIG_0` when `feature_enable.device_events_en` is set.
- Make 0x91 the generic `TT_SMC_MSG_TEST_CMD`: byte 0 is the command, byte 1 a submessage ID, and the payload starts at word 1. Event records use submessage `TT_SUB_MSG_TEST_EVENT_RECORD` (0x1), so host callers must set byte 1; an unknown submessage returns `ENOTSUP`. 0x91 is new in 19.18 (as `TT_SMC_MSG_TEST_EVENT_RECORD`), so there is nothing to migrate.

### Telemetry

- Rename `TAG_TDP` (7) and `TAG_TDP_LIMIT_MAX` (64) to `TAG_VCORE_POWER` and `TAG_VCORE_POWER_LIMIT_MAX`. The tag numbers are unchanged.
- Report the HDMA change in bit 3 (`hdma_host_channel_1`) of `TAG_FW_CAPABILITIES_0` and `TAG_FW_ACTIVE_CONFIG_0`.
- Report power in mW for every board regulator rail (VCOREM, SERDES VDDL/VDD/VDDH, GDDR VDDR, GDDR VDDA east/west), in addition to GDDR IO. At the ~1 ms DVFS cadence, each GDDR IO rail refreshes every 2 ms and each other rail every 8 ms.
- Add the extended board ID fields (83-85) to telemetry for products that use an extended board ID.
- Add `TAG_CCFGOVR_STATE` (81), the state of the `ccfgovra` and `ccfgovrb` banks and whether the applied bank holds an override, and `TAG_CCFGOVR_SEQ` (82), the applied bank's sequence number.
- Add efuse-harvested bitmaps: `TAG_EFUSE_HARVESTED_TENSIX_COL` (95), `TAG_EFUSE_HARVESTED_GDDR` (96), `TAG_EFUSE_HARVESTED_ETH` (97) and `TAG_EFUSE_HARVESTED_L2CPU` (98), for the Tensix columns, GDDR instances, Ethernet instances and L2CPU clusters respectively.
- Add `TAG_GDDR_MRISC_TRANSLATED_ROW` (87): the MRISC FW port's row within each translated GDDR slot, one nibble per slot (`0xF0200202` with `HARVEST_UNIFORM` and one GDDR harvested, `0x20200202` with none).
- Add `TAG_GDDR_MRISC_UNRESPONSIVE` (99): one bit per GDDR instance whose MRISC did not take or complete the last PHY wakeup or powerdown message. A set bit means the instance has stopped following power state changes and the chip needs a reset. It clears when the instance completes a later message or is reset, and only changes when a message is sent.
- Add `TAG_SUBSTRATE_VERSION` (100): the substrate version fused in efuse (`A0` to `A3`), or 0 if the fuse holds none. Lots known to be fused with an older version are reported as A3.

### GDDR

- Update MRISC to 2.18, replacing the 1D CA VREFC sweep with 2D CA eye centering and searching CA termination and PHY CA TX drive pairs. The SMC seeds and latches the result through `gddrcal` (now v4, v3 converted on read) and only latches a passing boot CA verdict.
- Re-enable GDDR PHY powerdown on all boards, Galaxy included, undoing the v19.17.1 Galaxy workaround and its 1.6 kW idle power increase. MRISC 2.18 backs out an unacknowledged self-refresh entry or low-power ack, and the tracked MRISC power state only changes when the transition succeeds. The power setting timeout is 6 s and the memtest timeout 1.5 s.
- Fix torn 64-bit wall clock reads in MRISC that could spuriously set the sticky `gddr_error` (shown as "fail" in `tt-smi`).
- Do not read info from masked GDDR instances.
- Move MRISC FW to new NOC 0 endpoints for performance: GDDR 0 from port 2 (0-11) to port 0 (0-0), GDDR 1 to 3 from port 0 to port 1 (0-10, 0-4, 0-7), and GDDR 4 to 7 stay on port 0 (9-11, 9-3, 9-8, 9-6). `TAG_GDDR_MRISC_NOC2AXI_PORT` (72) reports the ports in use.
- Add `dram_table.mrisc_port_layout` to the firmware table, also settable through ccfgovr. `HARVEST_UNIFORM` picks each GDDR's MRISC FW port from its translated slot, so with at most one GDDR harvested MRISC FW lands at the same translated coordinates whichever GDDR is harvested. It falls back to `LEGACY` (the default, a fixed port per GDDR) with more than one GDDR disabled or without NOC translation. NOC translation is unchanged. Galaxy CF uses `HARVEST_UNIFORM`; all other boards, including P100A, use `LEGACY`.
- `TT_SMC_MSG_POWER_SETTING` no longer hangs on a GDDR MRISC that stopped servicing its mailbox (held in reset, hung or crashed). Previously the message loop blocked for 1 s, skipped the remaining instances and reported success. Now the unresponsive instance is skipped, the others are still messaged, and the handler returns failure with the per-instance mask in `data[1]`. `power_state[]` only updates for domains that changed. The wait is `CONFIG_TT_BH_ARC_MRISC_POWER_SETTING_TIMEOUT_MS` (default 6000 ms, the time MRISC 2.18 needs to back out an unacknowledged powerdown), which a board can lower.

### Power & Voltage

- Apply a 45 mV voltage margin at every frequency. Non-SS chips previously got only 25 mV below 1200 MHz, and some failed there. This is a temporary patch.
- Galaxy: lower the default `max_vcore_power_limit` (formerly `max_tdp_limit`) from 200 W to 180 W on all board revisions. The default `vcore_power_limit` is unchanged, and the ceiling can still be raised per board with `bh-mod`, up to 200 W.
- Rename "TDP" to VCORE power throughout the SMC firmware: the message, the telemetry tags and the firmware table fields. Wire values are unchanged. See the migration guide.
- Expose `chip_limits.vdd_min` to `bh-mod` (`CCFGOVR`), so a per-chip raise survives `tt-flash` updates.
- Set `board_power_limit` in the `GALAXY_2` firmware table.

### Galaxy 2

- Add the `galaxy_2` board to the firmware table and support the extended board ID.
- Skip regulator initialization, allow unconstrained PCIe speed, and use 1 SerDes on recovery images.
- DMC: report 450 W max power, add the PMBus device, and improve the board configuration and pinctrl.
- Add a recovery option with the correct UPI, and improve flash progress reporting.
- Sign `galaxy_2` firmware images in CI.

### SPI Flash

- Size flash transfers to the SSI FIFOs: 52-byte programs and 1 KiB reads in quad mode, 8-byte programs and 256-byte reads in single-lane mode. A page program that needed a TX FIFO refill could previously be cut short.
- Poll page programs without sleeping, and mark the SSI as FIFO-bound with an RX FIFO depth of 256.

### DMC & Drivers

- PMBus: do not use PEC for the format readback on the efuse device, and decode `dmc_efuse` telemetry in DIRECT mode.
- UART: fix the virtual UART TX path (blocking poll out, read the slot before advancing the head).
- Add a mutex to the JTAG driver.
- Add opt-in DMC shell commands for SMC access.
- Make the reset write bank-wide to fix Tensix release stagger.
- Allow `pyocd` on `tt_blackhole`.

### Tooling

- Add a script to dump raw telemetry, and use numeric telemetry tags for `tt-dal` 0.2.
- Add the `gr_pcie_gdb` west runner for Grendel SMC debug.
- Share one extracted Sival SDK across builds, add all script dependencies to `requirements.txt`, and support the patch release candidate cycle in `update_versions`.
- Update the Zephyr fork for the DesignWare SSI MSPI changes the SPI flash work relies on.
- Add a documentation page on switching Galaxy Ethernet between 200G and 330G.

## Grendel

### Boards & SoC

- Add `qsr1a1` BL1 and BL0p5 support, with new tests, and `sival` drop corrections.
- Add the `tt_mmk`, `tt_keraunos` and `sep` cluster boards for Mimir separate boot.
- Expose 16 DMA channels on `tt_grendel_smc`.
- Make the fatal error handler weak, and disable M0 in BL1.
- Run the `tt_grendel_filter` test on Keraunos and cover its error paths.

### Libraries

- OCCP: verify the header of responses.
- Read the board ID from straps in the `mis` app.

## Tests & CI

- Run Galaxy tests in the nightly CI, and target the `syseng` runner group for hardware jobs.
- Cache release firmware bundles across boot_fs pytest runs, and enlarge the `vuart0` TX ring for tests.
- Add a `bh-mod` stress test, and a device event ring smoke test.
- Add a flag to `run-smoke.sh` to error on SRAM overflow, and raise the CSM size in the flash test overlays.
- Document the mirror PR flow for CI.
- Add a release validation workflow that flashes the shared CI boards with each release candidate and runs the release candidate tests.
- Add a nightly Power CI workflow that measures power and telemetry on the SysEng Blackhole boards, and pin `bh-mod` to luwen `bh-mod-v2.5.0` in the hardware jobs.
- Raise the CSM size in the Blackhole SMC devicetree to 256 KiB so directly booted tests and samples fit. The production application defines its own regions.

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
