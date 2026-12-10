# outbound-gateway

The order path for a two-leg arbitrage engine, in C++20: from a trading decision to bytes on the wire in about **2 µs**, with pre-trade risk checks, a kill switch and leg-out handling built in.

It covers the part of an execution engine that is hardest to buy off the shelf and easiest to get wrong. Market data comes in, the strategy decides, and this code gets the order out fast, refuses it if it is unsafe, and keeps the two legs hedged when venues misbehave.

## What's in it

| Piece | What it does |
|---|---|
| **Order model** (`order.hpp`) | One internal order format and lifecycle for every venue. Handles fills that arrive before the ack, fills that race a cancel, and refuses overfills. |
| **Pre-trade risk** (`risk.hpp`) | Seven inline checks: kill switch, max quantity, max notional, price band against a reference price, position limit *including open orders*, message-rate throttle, missing reference price. About 7 ns per check run, no allocation. |
| **FIX encoder** (`fix_template.hpp`) | Messages are laid out once at startup with fixed-width slots. Sending an order overwrites six fields and recomputes the checksum. About 11× faster than QuickFIX. |
| **FIX session** (`fix_session.hpp`) | FIX 4.4 over TCP: logon, heartbeats, test requests, sequence numbers, gap detection, logout. `TCP_NODELAY`, non-blocking, zero-copy parsing. |
| **Order gateway** (`order_gateway.hpp`) | Signal → risk → encode → send, with a TSC timestamp at every hop *on the order itself*. Execution reports update order state and risk positions. |
| **Leg manager** (`leg_manager.hpp`) | Hedges every entry fill on the other leg immediately. On a leg-out (hedge rejected, partially filled or unanswered), it retries wider, then unwinds the first leg, then raises an alert. |
| **Mock venue** (`src/mock_venue.cpp`) | FIX acceptor with configurable delays and reject, partial-fill and silence rates, to test all of the above. |

## Results

Measured on a 2-core cloud VM (Intel Xeon 2.1 GHz) over TCP loopback with the standard Linux network stack. Full output is in [`results/latency_report.md`](results/latency_report.md); rerun it with `scripts/run_bench.sh`.

**Hot-path pieces**, timed per operation:

| Operation | p50 | p99 |
|---|---:|---:|
| Pre-trade risk check (all checks) | 7 ns | 10 ns |
| Build a NewOrderSingle: pre-built template | **126 ns** | 173 ns |
| Build a NewOrderSingle: `snprintf` every field | 745 ns | 1.34 µs |
| Build a NewOrderSingle: QuickFIX, reusing the message | 1.46 µs | 2.55 µs |
| SPSC ring push + pop | 7 ns | 8 ns |

**Whole outbound path**, 20,000 real orders to a mock venue:

| Stage | p50 | p99 |
|---|---:|---:|
| Signal → risk checked | 64 ns | 2.04 µs |
| Risk → fields written | 110 ns | 167 ns |
| Seq + checksum + `write()` | 2.03 µs | 3.02 µs |
| **Signal → bytes in the kernel** | **2.22 µs** | 4.70 µs |
| Sent → ack back (loopback round trip) | 6.03 µs | 18.6 µs |

**Where the time goes:** about 90% of the engine's 2.2 µs is the `write()` system call. The engine's own code (risk + encode) is under 200 ns. The next step is kernel-bypass networking (Solarflare Onload / ef_vi / TCPDirect, or DPDK), which is where tick-to-wire drops below a microsecond. The code is structured so the transport can be swapped without touching risk or encoding.

These numbers are from a shared cloud VM with no CPU isolation. On tuned hardware (isolated cores, `nohz_full`, no frequency scaling) the tails get much tighter.

## Demo

`scripts/run_demo.sh` starts two mock venues and runs the engine against both:

- **Leg A**: a well-behaved equity broker.
- **Leg B**: a perpetual futures venue that rejects 15% of orders, partially fills 20% and ignores 5%.

The engine fires 40 signals. Every entry fill on A is hedged on B. When B misbehaves, you can watch the leg-out policy work:

```
 250.6 ms  hedge 2000000000009: no answer after 100 ms, canceling
 250.7 ms  LEG-OUT: hedge 2000000000009 ended Canceled with 100 unhedged
 250.9 ms  LEG-OUT: hedge 2000000000014 ended Rejected with 100 unhedged
 250.9 ms  unwind 1000000000013 sent on A for 100
 251.2 ms  unwind 1000000000013 filled 100 @ 100.3501 on A: back to flat
```

After 30 signals it pulls the **soft kill** (no new entries, but hedges in flight finish, because they reduce risk), then the **hard kill** (risk refuses every order). It ends flat:

```
signals 40 | halted 10 | entry fills 30 | hedged 28 | leg-outs 11 | retries 9 | unwinds 2 | alerts 0
position: leg A -650, leg B +650, net exposure +0
```

## Design decisions

- **Fixed-width FIX templates.** Zero-padded slots mean BodyLength never changes, so an order is six overwrites plus a checksum. FIX allows leading zeros in numeric fields; for a counterparty that doesn't, the slot width is set per venue.
- **Fixed-point prices** (4 decimals, `int64`). No floating point anywhere on the order path.
- **Risk counts open orders.** A position limit that only counts fills can be blown through by a burst of orders in flight.
- **Never replay old orders.** A latency-arb order resent seconds later is a different trade, so a ResendRequest gets a SequenceReset-GapFill instead.
- **Process fills through a sequence gap.** Gaps are detected and logged, but later messages are still processed at once. A late fill is worth more than a perfectly ordered one.
- **Two kill switches.** Soft halts entries but lets risk-reducing hedges and unwinds complete. Hard refuses everything. Pulling a hard kill mid-hedge would leave you exposed.
- **Latency is measured on real orders.** Each order carries its own timestamps, so the numbers in production come from the same code path as the benchmark.
- **Transport is a template parameter.** Tests run the real gateway against a recording fake. Production swaps in a kernel-bypass transport the same way.

## Build and run

Needs Linux on x86-64, a C++20 compiler and CMake. QuickFIX (`libquickfix-dev`) is optional: it is the benchmark baseline and a second check on our encoder output in the tests.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/tests              # 87 checks
./scripts/run_demo.sh      # two-leg demo against mock venues
./scripts/run_bench.sh     # writes results/latency_report.md
```

## Layout

```
include/og/
  order.hpp          order model and state machine
  risk.hpp           pre-trade risk and kill switch
  fix_template.hpp   pre-built FIX messages
  fix_parser.hpp     framing and zero-copy field access
  fix_session.hpp    FIX 4.4 session over TCP
  order_gateway.hpp  signal -> wire, exec reports -> state
  leg_manager.hpp    hedging and leg-out policy
  spsc_ring.hpp      lock-free strategy -> gateway handoff
  clock.hpp, stats.hpp
src/   mock_venue.cpp, demo.cpp
bench/ bench_micro.cpp, bench_e2e.cpp, QuickFIX shim
tests/ test_main.cpp
```

## Next steps

- Kernel-bypass transport (Onload / ef_vi / TCPDirect)
- Native binary order protocols alongside FIX (OUCH, BOE, exchange-specific binary APIs)
- Strategy and gateway on separate pinned cores, connected by the SPSC ring
- Cancel/replace (35=G) and per-venue message throttles
- Journaling for restart recovery, and drop-copy reconciliation
- Hedge ratios other than 1:1, and per-instrument tick sizes and lot sizes
- Hardware timestamps (PTP) for true wire-to-wire measurement

## License

MIT. See [LICENSE](LICENSE).
