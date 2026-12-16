#!/usr/bin/env bash
# Record when a release validation test step starts.
#
# Usage: mark.sh <step name>
#
# Appends {"step":"<name>","at":"<UTC time>"} to $TELEMETRY_DIR/steps.jsonl,
# the directory start.sh wrote to. The Power CI Dashboard cuts the capture
# into one window per step. Does nothing when TELEMETRY_DIR is not set, and
# always exits 0, so a test step never fails because of it.
[ -n "${TELEMETRY_DIR:-}" ] && [ -n "${1:-}" ] || exit 0
printf '{"step":"%s","at":"%s"}\n' "$1" "$(date -u +%FT%TZ)" >> "$TELEMETRY_DIR/steps.jsonl" || true
exit 0
