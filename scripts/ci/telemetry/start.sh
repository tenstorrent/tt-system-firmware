#!/usr/bin/env bash
# Start the telemetry readers for one release validation iteration.
#
# Usage: start.sh <telemetry dir> <board> <iteration>
#
# Run from the tt-metal directory: tt-smi comes from the venv at .env and
# the reader from the venv at .env-telemetry (pyluwen >= 0.9). Outside CI,
# TELEMETRY_PYTHON names the interpreter that has pyluwen, for example
#   TELEMETRY_PYTHON=~/venv/bin/python3 scripts/ci/telemetry/start.sh /tmp/telemetry quietbox2 1
# and tt-smi is taken from PATH when there is no .env. RELEASE_TAG,
# BUNDLE_RUN_ID and GITHUB_RUN_ID go into capture.json when they are set.
#
# Output in <telemetry dir>: capture.json, tt-smi.json, telemetry.csv (one
# row per chip per second), telemetry.log, telemetry.pid, and on a galaxy
# ipmi_power.csv, ipmi.log, ipmi.pid. mark.sh appends to steps.jsonl and
# stop.sh ends the capture. A reader that fails never fails the iteration:
# this script always exits 0 and prints a ::warning:: line instead.
set -uo pipefail

dir="${1:?telemetry dir}"
board="${2:?board}"
iteration="${3:?iteration}"
scripts="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python="${TELEMETRY_PYTHON:-.env-telemetry/bin/python3}"

mkdir -p "$dir"

if [ -f .env/bin/activate ]; then
  # shellcheck disable=SC1091
  ( source .env/bin/activate && tt-smi -f "$dir/tt-smi.json" ) > /dev/null 2>&1 \
    || echo "::warning::tt-smi snapshot failed."
else
  tt-smi -f "$dir/tt-smi.json" > /dev/null 2>&1 || echo "::warning::tt-smi snapshot failed."
fi

json() {  # <string>: the string as a JSON literal
  local s=${1//\\/\\\\}
  s=${s//\"/\\\"}
  printf '"%s"' "$s"
}
printf '{"board":%s,"iteration":%d,"release_tag":%s,"bundle_run_id":%s,"run_id":%s,"started_at":%s,"sample_s":1}\n' \
  "$(json "$board")" "$iteration" "$(json "${RELEASE_TAG:-}")" "$(json "${BUNDLE_RUN_ID:-}")" \
  "$(json "${GITHUB_RUN_ID:-}")" "$(json "$(date -u +%FT%TZ)")" > "$dir/capture.json"

if [ -c /dev/ipmi0 ] && command -v ipmitool > /dev/null; then
  nohup python3 "$scripts/poll_ipmi_power.py" --out "$dir/ipmi_power.csv" --interval 2 \
    > "$dir/ipmi.log" 2>&1 < /dev/null &
  echo $! > "$dir/ipmi.pid"
fi

if ! command -v "$python" > /dev/null; then
  echo "::warning::No telemetry interpreter at $python: the iteration runs without chip telemetry."
  exit 0
fi
nohup "$python" "$scripts/read_telemetry.py" \
  --csv "$dir/telemetry" --workload "iter-$iteration" --delay 1 \
  --report "$dir/telemetry_report.json" \
  > "$dir/telemetry.log" 2>&1 < /dev/null &
echo $! > "$dir/telemetry.pid"
sleep 5
if kill -0 "$(cat "$dir/telemetry.pid")" 2> /dev/null; then
  echo "Telemetry reader started."
else
  echo "::warning::The telemetry reader did not start: the iteration runs without chip telemetry."
  cat "$dir/telemetry.log"
fi
exit 0
