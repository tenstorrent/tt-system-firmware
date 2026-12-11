# Changelog

All notable changes to the spirom proto files will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## Unreleased

- Renamed `FwTable.ChipLimits.tdp_limit` to `vcore_power_limit` and
  `max_tdp_limit` to `max_vcore_power_limit` (same for `FwTableOverride`). The limit is
  applied to VCORE power, not board power. Field numbers (5 and 16) are unchanged, so the
  binary encoding is identical; only the text-format field names in `fw_table.txt` and
  generated code change.

## 0.1.0 - 15/08/2024

- First addition of spirom protobufs.
- Added 3 different protobuf files:
  - fw_table.proto : Values that can be modified by flashing the board
  - flash_info.proto: Meta data from the flashing process
  - read_only.proto: values that are not expected to change by flashing