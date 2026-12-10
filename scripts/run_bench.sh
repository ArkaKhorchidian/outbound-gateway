#!/usr/bin/env bash
# Runs the microbenchmarks and the end-to-end benchmark, and writes
# results/latency_report.md. Pins the engine to CPU 0 and the mock venue to
# CPU 1 (busy-polling), so run it on a machine with at least two cores.
set -euo pipefail
cd "$(dirname "$0")/.."
B=build
[ -x "$B/bench_micro" ] || { cmake -S . -B "$B" -DCMAKE_BUILD_TYPE=Release >/dev/null && cmake --build "$B" -j >/dev/null; }
mkdir -p results
OUT=results/latency_report.md

"$B/mock_venue" --port 9101 --comp BROKER --busy --cpu 1 2>/dev/null &
PV=$!
trap 'kill $PV 2>/dev/null || true' EXIT
sleep 0.3

{
  echo "# Latency report"
  echo
  echo "- Host: $(lscpu | sed -n 's/^Model name: *//p'), $(nproc) cores, $(uname -r)"
  echo "- Compiler: $(c++ --version | head -1), -O3 -march=native"
  echo "- Date: $(date -u +%Y-%m-%dT%H:%MZ)"
  echo
  echo '## Hot-path pieces'
  echo
  "$B/bench_micro" 0
  echo
  echo '## Whole outbound path, over TCP loopback'
  echo
  "$B/bench_e2e" 9101 20000 0
} | tee "$OUT"
echo
echo "Written to $OUT"
