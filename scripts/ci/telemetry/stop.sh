#!/usr/bin/env bash
# Stop the telemetry readers that start.sh started.
#
# Usage: stop.sh <telemetry dir>
#
# Appends the "end" line to steps.jsonl, sends INT to the chip reader (it
# writes its report) and TERM to the IPMI poller, waits up to 30 s for each
# before KILL, prints the reader's log and gzips the CSVs. Always exits 0.
set -uo pipefail

dir="${1:?telemetry dir}"
[ -d "$dir" ] || exit 0
printf '{"step":"end","at":"%s"}\n' "$(date -u +%FT%TZ)" >> "$dir/steps.jsonl"

stop() {  # <pid file> <signal> <script name>: wait up to 30 s for the process to exit, then KILL
  local pid
  pid="$(cat "$1" 2> /dev/null || true)"
  rm -f "$1"
  [ -n "$pid" ] && kill -0 "$pid" 2> /dev/null || return 0
  # A reader that already exited may have left its PID to another process.
  if ! cat "/proc/$pid/cmdline" 2> /dev/null | tr '\0' ' ' | grep -q -- "$3"; then
    echo "PID $pid is not $3 any more, not signalled."
    return 0
  fi
  kill "-$2" "$pid" 2> /dev/null || true
  for _ in $(seq 1 30); do
    kill -0 "$pid" 2> /dev/null || return 0
    sleep 1
  done
  kill -KILL "$pid" 2> /dev/null || true
}
stop "$dir/telemetry.pid" INT read_telemetry.py
stop "$dir/ipmi.pid" TERM poll_ipmi_power.py
cat "$dir/telemetry.log" 2> /dev/null || true
gzip -f "$dir"/*.csv 2> /dev/null || true
exit 0
