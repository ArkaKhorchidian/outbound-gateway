# Latency report

- Host: Intel(R) Xeon(R) Processor @ 2.10GHz, 2 cores, 6.18.44-fc-v1045
- Compiler: c++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0, -O3 -march=native
- Date: 2026-12-01T22:45Z

## Hot-path pieces

Microbenchmarks (pinned to CPU 0, timer overhead 22 ns subtracted, 200000 iterations each)

| operation                                |        p50 |        p99 |      p99.9 |        max |        n |
|------------------------------------------|-----------:|-----------:|-----------:|-----------:|---------:|
| pre-trade risk check (all 7 checks)      |       7 ns |      10 ns |      16 ns |  343.88 us |   200000 |
| NewOrderSingle: pre-built template       |     126 ns |     173 ns |     250 ns |    3.12 ms |   200000 |
| NewOrderSingle: snprintf every field     |     745 ns |    1.34 us |   12.29 us |  119.55 us |   200000 |
| NewOrderSingle: QuickFIX (reused msg)    |    1.46 us |    2.55 us |   15.59 us |    2.45 ms |   200000 |
| SPSC ring push + pop (same core)         |       7 ns |       8 ns |      14 ns |   27.39 us |   200000 |

(sink 0)

## Whole outbound path, over TCP loopback

End-to-end outbound path: 20000 orders over TCP loopback to a busy-polling mock venue

| stage                                    |        p50 |        p99 |      p99.9 |        max |        n |
|------------------------------------------|-----------:|-----------:|-----------:|-----------:|---------:|
| signal -> risk checked                   |      64 ns |    2.04 us |    5.77 us |   68.59 us |    18000 |
| risk -> fields written                   |     110 ns |     167 ns |     207 ns |   14.86 us |    18000 |
| seq + checksum + write() syscall         |    2.03 us |    3.02 us |   17.83 us |   38.99 us |    18000 |
| signal -> bytes in kernel (total)        |    2.22 us |    4.70 us |   19.56 us |   71.40 us |    18000 |
| sent -> ack received (round trip)        |    6.03 us |   18.60 us |  315.74 us |  602.75 us |    18000 |
| sent -> fill received (round trip)       |   12.27 us |   30.51 us |  382.16 us |    2.05 ms |    18000 |
