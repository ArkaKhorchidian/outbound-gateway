// End-to-end outbound benchmark: real orders through risk, template, FIX
// session and a TCP socket to a mock venue on the same host, one at a time.
// Start the venue first:
//   mock_venue --port 9101 --comp BROKER --busy --cpu 1
#include <sched.h>

#include <cstdio>
#include <cstdlib>
#include <vector>

#include "og/clock.hpp"
#include "og/fix_session.hpp"
#include "og/order_gateway.hpp"
#include "og/stats.hpp"

using namespace og;

int main(int argc, char** argv) {
  const uint16_t port = argc > 1 ? uint16_t(atoi(argv[1])) : 9101;
  const int n = argc > 2 ? atoi(argv[2]) : 20'000;
  const int cpu = argc > 3 ? atoi(argv[3]) : 0;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  sched_setaffinity(0, sizeof set, &set);

  const TscClock clk = TscClock::calibrate();
  FixSession s("ARBENGINE", "BROKER");
  s.set_quiet(true);
  if (!s.connect("127.0.0.1", port)) {
    fprintf(stderr, "connect failed: is mock_venue running on %u?\n", port);
    return 1;
  }
  s.logon();
  while (!s.logged_on()) {
    if (s.poll() < 0) return 1;
  }

  RiskLimits lim;
  lim.max_msgs_per_sec = 10'000'000;
  lim.max_position = 1'000'000'000;
  RiskEngine risk(lim);
  OrderGateway<FixSession> gw(s, risk, 0, 1'000'000'000'000ull);
  const uint16_t sym = gw.add_instrument("EQ1", 100 * kPxScale);
  s.set_handler([&](const FixMsg& m) { gw.on_message(m); });

  for (int i = 0; i < n; ++i) {
    const Side side = (i & 1) ? Side::Sell : Side::Buy;  // stay flat
    const uint64_t id = gw.send_ioc(sym, side, 100, 100 * kPxScale, rdtsc());
    if (!id) {
      fprintf(stderr, "order %d refused by risk\n", i);
      return 1;
    }
    while (!gw.find(id)->terminal()) {
      if (s.poll() < 0) return 1;
    }
  }

  std::vector<double> risk_ns, encode, send, total, ack, fill;
  size_t skip = size_t(n) / 10;  // first 10% is warm-up
  size_t k = 0;
  for (const Order& o : gw.orders()) {
    if (k++ < skip || !o.t_sent) continue;
    risk_ns.push_back(clk.to_ns(o.t_risk - o.t_signal));
    encode.push_back(clk.to_ns(o.t_encoded - o.t_risk));
    send.push_back(clk.to_ns(o.t_sent - o.t_encoded));
    total.push_back(clk.to_ns(o.t_sent - o.t_signal));
    if (o.t_ack) ack.push_back(clk.to_ns(o.t_ack - o.t_sent));
    if (o.t_first_fill) fill.push_back(clk.to_ns(o.t_first_fill - o.t_sent));
  }

  printf("End-to-end outbound path: %d orders over TCP loopback to a busy-polling mock venue\n\n", n);
  print_header();
  print_row("signal -> risk checked", percentiles(risk_ns));
  print_row("risk -> fields written", percentiles(encode));
  print_row("seq + checksum + write() syscall", percentiles(send));
  print_row("signal -> bytes in kernel (total)", percentiles(total));
  print_row("sent -> ack received (round trip)", percentiles(ack));
  print_row("sent -> fill received (round trip)", percentiles(fill));
  s.logout();
  return 0;
}
