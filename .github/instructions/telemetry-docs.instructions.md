---
applyTo: "lib/tenstorrent/fw_common/telemetry.h,lib/tenstorrent/fw_common/telemetry.c,lib/tenstorrent/bh_arc/telemetry_bh.c,lib/tenstorrent/bh_arc/telemetry_internal.c,lib/tenstorrent/bh_arc/telemetry_internal.h,lib/tenstorrent/gr_smc/telemetry_gr.c,doc/services/telemetry/index.rst,doc/services/runtime_telemetry/index.rst"
---

# Telemetry documentation accuracy

These instructions are about documentation accuracy only. Backwards compatibility of tags
and messages is covered in `.github/copilot-instructions.md`; do not repeat it here.

## Be conservative

Leave a comment only when you can point to a specific, concrete contradiction between the
documentation and the code in this pull request. If you are unsure, say nothing. Do not
comment on wording, style, or completeness, and do not ask for documentation of tags the
pull request does not touch. At most one comment per tag.

## When to comment

A comment is warranted when this pull request does one of the following and the `@brief`
or detail text of the affected tag in `lib/tenstorrent/fw_common/telemetry.h`, or the
prose in `doc/services/telemetry/index.rst`, now disagrees with the code:

- Changes how a tag value is computed, scaled, truncated, packed or sampled: its unit, its
  bit layout, its source (register, sensor, PMBus/AVS rail, DMC message, MRISC table), or
  whether it is an instantaneous sample or an average.
- Changes when a tag is refreshed, for example static versus dynamic, the update interval,
  or a value that is now pushed by another component instead of measured.
- Starts or stops populating a tag, so that a tag documented as "not populated" now has a
  value, or the reverse.
- Edits `telemetry.h` or the telemetry `.rst` pages in a way that contradicts the code.
  Check the claim against the code before commenting.

## How to check

Follow the tag from its write in `lib/tenstorrent/bh_arc/telemetry_bh.c` (Blackhole) or
`lib/tenstorrent/gr_smc/telemetry_gr.c` (Grendel) to the function that provides the value,
and read the unit and scaling there. If the pull request changes a producer, find the tag
that consumes it. If you cannot open the file that provides the value, say that you could
not verify the claim instead of guessing.

Tags named like limits are easy to misread. For example `TAG_TDP` and `TAG_TDC` are
measured core power and current; the limits are `TAG_TDP_LIMIT_MAX` and `TAG_TDC_LIMIT_MAX`.
Judge a tag by what the code writes, not by its name.

## What a good comment looks like

State the tag, quote the documented claim, name the file and line that contradicts it, and
propose replacement text as a suggested change. If the source does not establish something
(for example an update rate set by another component), suggest wording that says so rather
than asserting it.
