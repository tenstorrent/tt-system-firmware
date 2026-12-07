# 19.18.0

## Migration Guide

> This is a working draft for the up-coming 19.18.0 release.

This document lists recommended and required changes for those migrating from the previous v19.17.0 firmware release to the new 19.18.0 firmware release.

## Blackhole

### L2CPU clock is owned by firmware

Host software must not write the L2CPU PLL (PLL4). Firmware sets the L2CPU clock from the
AICLK operating point, and a host write can run the L2CPU too fast for the current voltage.

Remove any host-side L2CPU PLL writes.
