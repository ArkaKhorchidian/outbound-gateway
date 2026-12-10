// End-to-end demo: a two-leg engine against two mock venues.
//
//   leg A: cash equity through a broker  (mock_venue --port 9001 --comp BROKER)
//   leg B: perpetual futures on a venue  (mock_venue --port 9002 --comp PERPVENUE ...)
//
// Fires signals, hedges every entry fill on B, shows leg-outs being retried
// or unwound, then pulls the kill switches and prints a latency report.
#include <sched.h>

#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>

#include "og/clock.hpp"
#include "og/fix_session.hpp"
#include "og/leg_manager.hpp"
#include "og/order_gateway.hpp"
#include "og/risk.hpp"
#include "og/stats.hpp"

using namespace og;

namespace {

struct Opts {
  uint16_t port_a = 9001, port_b = 9002;
  int signals = 40;
  int kill_after = 30;  // soft kill after this many signals
  int interval_ms = 25;
  unsigned seed = 7;
};

bool wait_logon(FixSession& s, int timeout_ms) {
  const uint64_t until = mono_ns() + uint64_t(timeout_ms) * 1'000'000;
  while (mono_ns() < until) {
    if (s.poll() < 0) return false;
    if (s.logged_on()) return true;
  }
  return false;
}

void report(const char* title, const TscClock& clk, const std::deque<Order>& orders) {
  std::vector<double> risk, encode, send, total, ack;
  for (const Order& o : orders) {
    if (!o.t_sent) continue;
    risk.push_back(clk.to_ns(o.t_risk - o.t_signal));
    encode.push_back(clk.to_ns(o.t_encoded - o.t_risk));
    send.push_back(clk.to_ns(o.t_sent - o.t_encoded));
    total.push_back(clk.to_ns(o.t_sent - o.t_signal));
    if (o.t_ack) ack.push_back(clk.to_ns(o.t_ack - o.t_sent));
  }
  printf("\n%s\n", title);
  print_header();
  print_row("signal -> risk checked", percentiles(risk));
  print_row("risk -> fields written", percentiles(encode));
  print_row("seq + checksum + write()", percentiles(send));
  print_row("signal -> bytes in kernel (total)", percentiles(total));
  print_row("sent -> venue ack (loopback round trip)", percentiles(ack));
}

}  // namespace

int main(int argc, char** argv) {
  Opts o;
  for (int i = 1; i + 1 < argc; i += 2) {
    std::string a = argv[i];
    int v = atoi(argv[i + 1]);
    if (a == "--port-a") o.port_a = uint16_t(v);
    else if (a == "--port-b") o.port_b = uint16_t(v);
    else if (a == "--signals") o.signals = v;
    else if (a == "--kill-after") o.kill_after = v;
    else if (a == "--interval-ms") o.interval_ms = v;
    else if (a == "--seed") o.seed = unsigned(v);
  }

  const TscClock clk = TscClock::calibrate();

  FixSession sa("ARBENGINE", "BROKER"), sb("ARBENGINE", "PERPVENUE");
  if (!sa.connect("127.0.0.1", o.port_a) || !sb.connect("127.0.0.1", o.port_b)) {
    fprintf(stderr, "could not connect: start the mock venues first (scripts/run_demo.sh does)\n");
    return 1;
  }
  sa.logon();
  sb.logon();
  if (!wait_logon(sa, 2000) || !wait_logon(sb, 2000)) {
    fprintf(stderr, "logon timed out\n");
    return 1;
  }
  printf("Logged on to BROKER (leg A) and PERPVENUE (leg B)\n\n");

  RiskLimits lim;
  lim.max_order_qty = 1'000;
  lim.max_position = 5'000;
  lim.price_band_bps = 50;
  RiskEngine risk_a(lim), risk_b(lim);

  OrderGateway<FixSession> gw_a(sa, risk_a, 0, 1'000'000'000'000ull);
  OrderGateway<FixSession> gw_b(sb, risk_b, 1, 2'000'000'000'000ull);
  const int64_t ref = 100 * kPxScale;
  const uint16_t eq = gw_a.add_instrument("EQ1", ref);
  const uint16_t perp = gw_b.add_instrument("EQ1-PERP", ref);

  HedgePolicy pol;
  pol.hedge_timeout_ns = 100'000'000;
  LegManager<OrderGateway<FixSession>, OrderGateway<FixSession>> lm(gw_a, gw_b, eq, perp, pol);
  const uint64_t t0 = mono_ns();
  lm.set_log([&](const std::string& s) { printf("  %7.1f ms  %s\n", double(mono_ns() - t0) / 1e6, s.c_str()); });
  gw_a.set_listener(&lm);
  gw_b.set_listener(&lm);
  sa.set_handler([&](const FixMsg& m) { gw_a.on_message(m); });
  sb.set_handler([&](const FixMsg& m) { gw_b.on_message(m); });

  auto pump = [&](uint64_t for_ns) {
    const uint64_t until = mono_ns() + for_ns;
    do {
      sa.poll();
      sb.poll();
      lm.poll(mono_ns());
    } while (mono_ns() < until);
  };

  std::mt19937 rng(o.seed);
  std::uniform_int_distribution<int> coin(0, 1), drift(-3, 3);
  int64_t mid = ref;

  for (int i = 1; i <= o.signals; ++i) {
    if (i == o.kill_after + 1) {
      printf("\n  >>> SOFT KILL: new entries halted, hedges in flight allowed to finish\n\n");
      lm.halt_entries();
    }
    mid += drift(rng) * kPxScale / 100;  // small random walk
    risk_a.set_ref_price(eq, mid);
    risk_b.set_ref_price(perp, mid);
    const Side side = coin(rng) ? Side::Buy : Side::Sell;
    const int64_t px_a = side == Side::Buy ? mid + mid * 5 / 10'000 : mid - mid * 5 / 10'000;
    const bool sent = lm.on_signal(side, 100, px_a, mid, rdtsc());
    if (sent) printf("  %7.1f ms  signal %d: %s 100 EQ1 @ %lld.%04lld\n", double(mono_ns() - t0) / 1e6, i,
                     side == Side::Buy ? "buy " : "sell", (long long)(px_a / kPxScale), (long long)(px_a % kPxScale));
    pump(uint64_t(o.interval_ms) * 1'000'000);
  }

  // Let anything in flight settle.
  for (int k = 0; k < 40 && lm.busy(); ++k) pump(25'000'000);

  printf("\n  >>> HARD KILL: risk engines refuse every order\n");
  risk_a.kill();
  risk_b.kill();
  const uint64_t refused = gw_a.send_ioc(eq, Side::Buy, 100, mid, rdtsc());
  printf("  test order after hard kill: %s\n", refused ? "SENT (bug!)" : "refused by risk (KillSwitch)");

  const PairStats& st = lm.stats();
  printf("\nSummary\n");
  printf("  signals %llu | halted %llu | entry fills %llu | hedged %llu | leg-outs %llu | retries %llu | unwinds %llu | alerts %llu\n",
         (unsigned long long)st.signals, (unsigned long long)st.halted, (unsigned long long)st.entry_fills,
         (unsigned long long)st.hedged, (unsigned long long)st.leg_outs, (unsigned long long)st.retries,
         (unsigned long long)st.unwound, (unsigned long long)st.alerts);
  printf("  position: leg A %+lld, leg B %+lld, net exposure %+lld\n", (long long)lm.pos_a(), (long long)lm.pos_b(),
         (long long)lm.net_exposure());
  printf("  protocol errors: A %llu, B %llu | sequence gaps: A %llu, B %llu\n",
         (unsigned long long)gw_a.protocol_errors(), (unsigned long long)gw_b.protocol_errors(),
         (unsigned long long)sa.gaps(), (unsigned long long)sb.gaps());

  report("Leg A outbound latency (all orders sent to the broker)", clk, gw_a.orders());
  report("Leg B outbound latency (all hedges sent to the perps venue)", clk, gw_b.orders());

  std::vector<double> f2h;
  for (uint64_t t : lm.fill_to_hedge_ticks()) f2h.push_back(clk.to_ns(t));
  printf("\nReaction time\n");
  print_header("measure");
  print_row("entry fill read -> hedge bytes in kernel", percentiles(f2h));
  printf("\nNote: the mock venues add their own processing time to the round trip; the outbound\n"
         "stages above are measured inside the engine and do not depend on the venue.\n");

  sa.logout();
  sb.logout();
  return 0;
}
