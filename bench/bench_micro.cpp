// Microbenchmarks for the hot-path pieces, each timed per operation with the
// TSC (timer overhead subtracted), compared with conventional ways of
// building the same NewOrderSingle.
#include <sched.h>

#include <cstdio>
#include <string>
#include <vector>

#include "og/clock.hpp"
#include "og/fix_template.hpp"
#include "og/risk.hpp"
#include "og/spsc_ring.hpp"
#include "og/stats.hpp"

#ifdef OG_HAVE_QUICKFIX
#include "quickfix_shim.hpp"
#endif

using namespace og;

namespace {

constexpr int kWarmup = 20'000;
constexpr int kIters = 200'000;

template <class F>
std::vector<double> measure(const TscClock& clk, double overhead_ns, F&& op) {
  for (int i = 0; i < kWarmup; ++i) op(i);
  std::vector<double> v;
  v.reserve(kIters);
  for (int i = 0; i < kIters; ++i) {
    const uint64_t a = rdtsc();
    op(i);
    const uint64_t b = rdtsc();
    const double ns = clk.to_ns(b - a) - overhead_ns;
    v.push_back(ns < 0 ? 0 : ns);
  }
  return v;
}

volatile uint64_t g_sink = 0;

}  // namespace

int main(int argc, char** argv) {
  int cpu = argc > 1 ? atoi(argv[1]) : 0;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  sched_setaffinity(0, sizeof set, &set);

  const TscClock clk = TscClock::calibrate();

  // Cost of the two timestamp reads themselves.
  std::vector<double> empty;
  for (int i = 0; i < kIters; ++i) {
    const uint64_t a = rdtsc();
    const uint64_t b = rdtsc();
    empty.push_back(clk.to_ns(b - a));
  }
  const double overhead = percentiles(empty).p50;

  printf("Microbenchmarks (pinned to CPU %d, timer overhead %.0f ns subtracted, %d iterations each)\n\n", cpu, overhead,
         kIters);
  print_header("operation");

  // 1. Pre-trade risk check on an order that passes every check.
  {
    RiskLimits lim;
    lim.max_msgs_per_sec = 1'000'000'000;  // never throttle in the benchmark
    lim.max_position = 1'000'000'000;
    RiskEngine risk(lim);
    risk.set_ref_price(0, 100 * kPxScale);
    Order o;
    o.qty = 100;
    o.px = 100 * kPxScale;
    o.side = Side::Buy;
    uint64_t now = 1;
    auto v = measure(clk, overhead, [&](int i) {
      o.side = (i & 1) ? Side::Sell : Side::Buy;  // keeps the position bounded
      g_sink += uint64_t(risk.check(o, now += 1000));
    });
    print_row("pre-trade risk check (all 7 checks)", percentiles(v));
  }

  // 2. Our template: patch 4 fields + seq + time, checksum. Ready to write().
  FixTemplate t;
  t.begin("D", "ARBENGINE", "BROKER");
  auto s_id = t.add_slot(11, 20);
  t.add_static(21, "1");
  t.add_static(55, "EQ1");
  t.add_static(54, "1");
  auto s_qty = t.add_slot(38, 9);
  t.add_static(40, "2");
  auto s_px = t.add_slot(44, 13);
  t.add_static(59, "3");
  auto s_tt = t.add_slot(60, FixTemplate::kTimeWidth);
  t.finish();
  {
    auto v = measure(clk, overhead, [&](int i) {
      const uint64_t w = wall_ns();
      t.put_uint(s_id, uint64_t(1'000'000 + i));
      t.put_uint(s_qty, 100);
      t.put_price(s_px, 100 * kPxScale + i % 100);
      t.put_time(s_tt, w);
      t.put_uint(t.seq_slot(), uint64_t(i + 1));
      t.put_time(t.time_slot(), w);
      g_sink += t.seal().size();
    });
    print_row("NewOrderSingle: pre-built template", percentiles(v));
  }

  // 3. Baseline: format the whole message with snprintf every time.
  {
    char body[512], msg[600];
    auto v = measure(clk, overhead, [&](int i) {
      const uint64_t w = wall_ns();
      time_t sec = time_t(w / 1'000'000'000ull);
      tm g;
      gmtime_r(&sec, &g);
      char ts[64];
      snprintf(ts, sizeof ts, "%04d%02d%02d-%02d:%02d:%02d.%03u", g.tm_year + 1900, g.tm_mon + 1, g.tm_mday,
               g.tm_hour, g.tm_min, g.tm_sec, unsigned((w / 1'000'000) % 1000));
      int bl = snprintf(body, sizeof body,
                        "35=D\00149=ARBENGINE\00156=BROKER\00134=%d\00152=%s\00111=%d\00121=1\00155=EQ1\00154=1\001"
                        "38=100\00140=2\00144=%.4f\00159=3\00160=%s\001",
                        i + 1, ts, 1'000'000 + i, 100.0 + (i % 100) / 10'000.0, ts);
      int ml = snprintf(msg, sizeof msg, "8=FIX.4.4\0019=%d\001%s", bl, body);
      unsigned sum = 0;
      for (int k = 0; k < ml; ++k) sum += static_cast<unsigned char>(msg[k]);
      ml += snprintf(msg + ml, sizeof msg - size_t(ml), "10=%03u\001", sum & 0xFF);
      g_sink += uint64_t(ml);
    });
    print_row("NewOrderSingle: snprintf every field", percentiles(v));
  }

#ifdef OG_HAVE_QUICKFIX
  // 4. Baseline: QuickFIX, reusing one message object and setting only the
  //    fields that change (the fairest way to use it).
  {
    auto v = measure(clk, overhead, [&](int i) { g_sink += qf_build_nos(i); });
    print_row("NewOrderSingle: QuickFIX (reused msg)", percentiles(v));
  }
#else
  printf("| %-40s | %10s |\n", "NewOrderSingle: QuickFIX", "not installed");
#endif

  // 5. Handing a signal from the strategy to the gateway (same thread here,
  //    so this is the instruction cost, not cross-core cache traffic).
  {
    struct Signal {
      uint64_t t;
      int64_t px, qty;
      uint32_t sym;
      uint8_t side;
    };
    static SpscRing<Signal, 1024> ring;
    auto v = measure(clk, overhead, [&](int i) {
      ring.try_push(Signal{uint64_t(i), 100, 100, 1, 1});
      Signal s{};
      ring.try_pop(s);
      g_sink += s.t;
    });
    print_row("SPSC ring push + pop (same core)", percentiles(v));
  }

  fprintf(stderr, "(sink %llu)\n", (unsigned long long)(g_sink & 1));  // keeps the work from being optimized away
  return 0;
}
