# Standalone Orion SLT recovery tool

`orion-slt-dmc-recover` updates an Orion SLT board over an ST-Link connected to
the DMC SWD header. It programs both the DMC internal flash (MCUboot and DMFW)
and the ASIC SPI boot filesystem.

It wraps `recover-blackhole.py` and the v19.17.3 recovery bundle (DMFW 0.33.3)
in a single x86_64 Linux executable. The test station needs no network, Python
or CMSIS pack install. The executable runs on Ubuntu 20.04 (glibc 2.31) and
newer.

On top of `recover-blackhole.py` it adds:

- a backup of the DMC flash and the SPI boot filesystem before erasing
- a readback and verify of both flashes after programming
- a PCIe check that rescans a card which is present but not responding
- a PGOOD check that power cycles the ASIC if it lost power after a DMC reset
- a hard timeout on every step that talks to the board, and distinct exit codes
- a downgrade to the original Orion SLT firmware, and a restore from a backup

## Build

```bash
./fetch-inputs.sh       # download the pinned inputs into vendor/
./build.sh              # build in an Ubuntu 20.04 container (needs docker)
```

The result is `dist/orion-slt-dmc-recover`.

`fetch-inputs.sh` takes the recovery scripts from this repository at the
v19.17.3 tag, not from the working tree, so that they match the bundle. It
checks the SHA-256 of the files it downloads.

`--downgrade` only works in a build that includes the old firmware. It is
attached to the
[Orion-SLT 2 Bring-Up](https://tenstorrent.atlassian.net/wiki/spaces/SP/pages/1703870606/Orion-SLT+2+Bring-Up)
page, which needs a login. To download it, create an
[API token](https://id.atlassian.com/manage-profile/security/api-tokens)
(without scopes) and run this before building:

```bash
export ATLASSIAN_EMAIL=<you>@tenstorrent.com
read -rs ATLASSIAN_API_TOKEN && export ATLASSIAN_API_TOKEN   # paste the token
./fetch-inputs.sh --with-downgrade
```

Or place `bmfw_orion_slt1.bin` (from the Confluence page) and `image.bin`
(`src/t6ifc/t6py/packages/tenstorrent/data/blackhole/spi-flash/ORION-1/image.bin`
from `syseng` at tag `slt_bh_v5.4`) in a folder and run
`./fetch-inputs.sh --downgrade-from <dir>`.

Two version limits in `requirements.txt` matter:

- `pyocd` must be older than 0.43, which removed an API the bundle's flash
  configuration uses.
- `protobuf` must be 5 or newer. With older versions the bundle's generated
  modules fail to import, and `recover-blackhole.py` only imports them after
  the erase.

## Run

> [!WARNING]
> A normal update erases the whole SPI flash and the DMC flash. The backup only
> covers the DMC flash, the SPI boot filesystem region (0x0-0x31e000) and any
> boot filesystem entry stored outside that region, not the rest of the SPI
> flash. The tool also removes and rescans every Tenstorrent PCIe device on the
> host, so do not run it while another card is in use.

```bash
sudo ./dist/orion-slt-dmc-recover                 # board id 0x37100000000
sudo ./dist/orion-slt-dmc-recover --pcb-id 1234   # board id 0x37100001234
sudo ./dist/orion-slt-dmc-recover --dry-run       # back up only, no erase
./dist/orion-slt-dmc-recover --list-probes        # list ST-Link serials
```

Pass `--adapter-id <serial>` if more than one probe is connected. A full run
takes about 5 minutes. The log, `backup/` and `readback/` are written to
`./orion_slt_dmc_<timestamp>/`, or to `--out-dir`.

| Exit code | Meaning | Board state |
|---:|---|---|
| 0 | success; PCIe problems are only a warning | updated |
| 2 | bad arguments | unchanged |
| 3 | no ST-Link found | unchanged |
| 4 | more than one ST-Link, pass `--adapter-id` | unchanged |
| 5 | not run as root | unchanged |
| 6 | failed before the erase | unchanged |
| 7 | erased but not fully programmed | will not boot, run again |
| 8 | readback does not match the image | unknown, run again once |
| 9 | a step timed out | see the log |
| 10 | programmed, but the readback failed | unverified, run again |

The DMFW update resets the card, which can leave it listed on PCIe but not
responding. The tool rescans it after 10 seconds. If `recover-blackhole.py` still
prints `Card did not recover successfully, try a reboot?`, the tool carries on to
verify the flash and then checks PCIe again.

### PGOOD recovery

Resetting the DMC also resets the ASIC. On Orion SLT, PGOOD sometimes falls about
0.5 s into the ASIC boot and stays low (20 of 665 resets on one board with
v19.17.3). The cause is not known yet. The DMC then keeps the ASIC in reset, and
the card stays off PCIe however often the bus is rescanned.

The tool checks PGOOD (DMC pin PC14) after every DMC reset it does, and whenever
the card does not respond on PCIe. If PGOOD is low it pulls the power reset (PD1)
low for 0.5 s, waits for PGOOD and rescans PCIe, up to 3 times.

When this happens, a banner marked with `!!` is printed at that point and again as
the last thing in the log, with the stage, the time and the result. The same data
is in `work/state.json` under `pgood`. The exit code does not change, so look for
the banner to count how often it happens:

```bash
grep -l "PGOOD WENT LOW" */orion-slt-dmc-recover.log
```

## Downgrade and restore

> [!WARNING]
> Both have only been tried on one board so far.

```bash
sudo ./dist/orion-slt-dmc-recover --downgrade           # old firmware (BMFW 0.3.1)
sudo ./dist/orion-slt-dmc-recover --restore <out-dir>   # backup from an earlier run
```

Both back up the board first, and accept `--dry-run` to stop before the erase.
They only erase the sectors they write, not the whole chip, and compare the
readback with the image before the board boots. The image is saved in `image/`
in the output folder. If a write is interrupted (exit code 7, 8, 9 or 10),
finish it with `--restore <out-dir>/image`.

`--downgrade` keeps the board's own read-only table, which holds its board id.
The old firmware expects the table at 0xfff000, outside `image.bin`, so
the tool copies it there. Pass `--pcb-id` or `--board-id` to write a new table
instead. This is required with `--skip-backup`, or if the board has no valid
table. PCIe is rescanned to check that the device re-enumerates, while the
ARC/DMC ping is skipped (old firmware does not support it). The same applies to
`--restore` if the backup contains the old firmware.

`--restore` writes back the backed up regions, including the read-only table. It
refuses a backup that is damaged, blank or not from an Orion SLT, and one from a
different board unless you pass `--allow-id-change`. Backups made by version
0.1.x also work, but they do not include the read-only table of a board that was
running the old firmware. For those, the table on the board is used, or the one
from `--pcb-id` or `--board-id`.

## Verify

The board boots between programming and readback, which changes the SPI flash:

- The DMC MCUboot installs the staged DMFW. This leaves the image at the start
  of the update slot, one sector below where it was staged, and erases the
  slot's trailer magic.
- `copy_done` and `image_ok` are set in the SMC image trailer.

Verify accepts exactly these changes, logs them, and fails on any other
difference in the programmed regions. `test_verify.py` covers this without
hardware, using images generated from the recovery bundle:

```bash
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt -c requirements.lock.txt
.venv/bin/python test_verify.py             # generated images only
.venv/bin/python test_verify.py <out-dir>   # also test a real run's readback
```

`test_write_image.py` covers `--downgrade` and `--restore` against a simulated
flash. It needs the old firmware in `vendor/` and takes about 5 minutes:

```bash
.venv/bin/python test_write_image.py
```
