#!/usr/bin/env bash
# Starts two mock venues, runs the two-leg demo against them, shuts them down.
#   leg A: equity broker, well behaved
#   leg B: perps venue that sometimes rejects, partially fills or goes silent
set -euo pipefail
cd "$(dirname "$0")/.."
B=build
[ -x "$B/demo" ] || { cmake -S . -B "$B" -DCMAKE_BUILD_TYPE=Release >/dev/null && cmake --build "$B" -j >/dev/null; }

"$B/mock_venue" --port 9001 --comp BROKER --ack-delay-us 100 --fill-delay-us 200 &
PA=$!
"$B/mock_venue" --port 9002 --comp PERPVENUE --ack-delay-us 150 --fill-delay-us 300 \
  --reject-rate 0.15 --partial-rate 0.20 --silent-rate 0.05 --seed 3 &
PB=$!
trap 'kill $PA $PB 2>/dev/null || true' EXIT
sleep 0.3

"$B/demo" --signals 40 --kill-after 30 --interval-ms 25 "$@"
