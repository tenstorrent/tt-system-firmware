# v19.18.0

> This is a working draft for the up-coming 19.18.0 release.

We are pleased to announce the release of TT System Firmware version 19.18.0 🥳🎉.

Major enhancements with this release include:

## What's Changed

## Wormhole

## Blackhole

* ccfgovr: the firmware now decodes override banks as a full `FwTable` and
  accepts any field in them. Which fields can be set is decided by bh-mod.
  The firmware still ignores `fw_bundle_version`, and drops an override of
  any numeric field outside its hard range, keeping the cmfwcfg value.
  `tdp_limit` and `max_tdp_limit` are capped at 200 W, and an overridden
  `tdp_limit` may not exceed `max_tdp_limit` when that is set. Previously an
  out-of-range `tdp_limit` override was applied and clamped later by the
  throttler.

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
