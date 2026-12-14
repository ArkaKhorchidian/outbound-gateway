// Unit tests: order state machine, risk checks, FIX encoding (checked against
// QuickFIX's parser when available), gateway handling of execution reports,
// leg-out handling and the SPSC ring.
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "og/fix_parser.hpp"
#include "og/fix_template.hpp"
#include "og/leg_manager.hpp"
#include "og/order.hpp"
#include "og/order_gateway.hpp"
#include "og/risk.hpp"
#include "og/spsc_ring.hpp"

#ifdef OG_HAVE_QUICKFIX
#include "quickfix_shim.hpp"
#endif

using namespace og;

static int g_pass = 0, g_fail = 0;
#define CHECK(c)                                                       \
  do {                                                                 \
    if (c)                                                             \
      ++g_pass;                                                        \
    else {                                                             \
      ++g_fail;                                                        \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
    }                                                                  \
  } while (0)

// ---------------------------------------------------------------------------
// Test doubles

struct FakeTransport {
  std::vector<std::string> sent;
  uint64_t seq = 1;
  bool fail = false;
  FixTemplate make_template(std::string_view type) const {
    FixTemplate t;
    t.begin(type, "ME", "THEM");
    return t;
  }
  bool send(FixTemplate& t, uint64_t w = wall_ns()) {
    if (fail) return false;
    t.put_uint(t.seq_slot(), seq++);
    t.put_time(t.time_slot(), w);
    sent.emplace_back(t.seal());
    return true;
  }
  FixMsg last() const {
    static std::string keep;
    keep = sent.back();
    FixMsg m;
    m.parse(keep);
    return m;
  }
};

using Gw = OrderGateway<FakeTransport>;

// Builds an execution report and feeds it to the gateway.
void exec_report(Gw& gw, uint64_t clordid, char exec_type, int64_t last_qty = 0, const char* last_px = "100.0000",
                 uint64_t orig = 0) {
  FixTemplate t;
  t.begin("8", "THEM", "ME");
  t.add_static(11, (long long)clordid);
  if (orig) t.add_static(41, (long long)orig);
  t.add_static(150, std::string_view(&exec_type, 1));
  if (last_qty) {
    t.add_static(32, (long long)last_qty);
    t.add_static(31, last_px);
  }
  t.finish();
  std::string s(t.seal());
  FixMsg m;
  m.parse(s);
  gw.on_message(m);
}

RiskLimits loose() {
  RiskLimits l;
  l.max_msgs_per_sec = 1'000'000;
  return l;
}

// ---------------------------------------------------------------------------

void test_state_machine() {
  Order o;
  o.qty = 100;
  CHECK(apply(o, OrdEvent::Ack) && o.state == OrdState::New);
  CHECK(apply(o, OrdEvent::Fill, 40) && o.state == OrdState::PartiallyFilled && o.filled == 40);
  CHECK(!apply(o, OrdEvent::Fill, 61));  // overfill refused
  CHECK(o.filled == 40);
  CHECK(apply(o, OrdEvent::Fill, 60) && o.state == OrdState::Filled);
  CHECK(!apply(o, OrdEvent::Fill, 1));  // terminal
  CHECK(!apply(o, OrdEvent::CancelSent));

  Order f;  // fill overtakes the ack
  f.qty = 10;
  CHECK(apply(f, OrdEvent::Fill, 10) && f.state == OrdState::Filled);

  Order c;  // fill races our cancel
  c.qty = 10;
  apply(c, OrdEvent::Ack);
  CHECK(apply(c, OrdEvent::CancelSent) && c.state == OrdState::PendingCancel);
  CHECK(apply(c, OrdEvent::Fill, 10) && c.state == OrdState::Filled);

  Order r;  // cancel refused
  r.qty = 10;
  apply(r, OrdEvent::Ack);
  apply(r, OrdEvent::CancelSent);
  CHECK(apply(r, OrdEvent::CancelReject) && r.state == OrdState::New);

  Order e;  // IOC remainder expires
  e.qty = 10;
  apply(e, OrdEvent::Ack);
  apply(e, OrdEvent::Fill, 4);
  CHECK(apply(e, OrdEvent::Expired) && e.state == OrdState::Canceled && e.leaves() == 0);
}

// A fill can overtake the venue's ack; the late ack must not count as a protocol error.
void test_late_ack_after_fill() {
  Order o;  // partial fill before the ack
  o.qty = 10;
  CHECK(apply(o, OrdEvent::Fill, 4) && o.state == OrdState::PartiallyFilled);
  CHECK(apply(o, OrdEvent::Ack) && o.state == OrdState::PartiallyFilled && o.filled == 4);

  Order f;  // full fill before the ack
  f.qty = 10;
  CHECK(apply(f, OrdEvent::Fill, 10) && f.state == OrdState::Filled);
  CHECK(apply(f, OrdEvent::Ack) && f.state == OrdState::Filled);
  CHECK(!apply(f, OrdEvent::Fill, 1) && !apply(f, OrdEvent::CancelSent));  // still terminal otherwise

  FakeTransport tr;
  RiskEngine risk(loose());
  Gw gw(tr, risk, 0, 1000);
  const uint16_t s = gw.add_instrument("EQ1", 100 * kPxScale);
  const uint64_t a = gw.send_ioc(s, Side::Buy, 100, 100 * kPxScale, rdtsc());
  const uint64_t b = gw.send_ioc(s, Side::Buy, 100, 100 * kPxScale, rdtsc());
  exec_report(gw, a, 'F', 40);
  exec_report(gw, a, '0');
  exec_report(gw, b, 'F', 100);
  exec_report(gw, b, '0');
  CHECK(gw.protocol_errors() == 0);
  CHECK(gw.find(a)->state == OrdState::PartiallyFilled && gw.find(a)->t_ack != 0);
  CHECK(gw.find(b)->state == OrdState::Filled);
}

void test_risk() {
  RiskLimits l;
  l.max_order_qty = 1000;
  l.max_notional = 50'000 * kPxScale;
  l.price_band_bps = 50;
  l.max_position = 1500;
  l.max_msgs_per_sec = 2;
  RiskEngine r(l);
  Order o;
  o.sym = 3;
  o.qty = 100;
  o.px = 100 * kPxScale;

  CHECK(r.check(o, 1) == RiskResult::NoRefPrice);
  r.set_ref_price(3, 100 * kPxScale);
  CHECK(r.check(o, 1) == RiskResult::Ok);
  CHECK(r.open_buy(3) == 100);

  Order big = o;
  big.qty = 1001;
  CHECK(r.check(big, 2) == RiskResult::MaxQty);
  Order rich = o;
  rich.qty = 600;  // 600 * 100 = 60k > 50k
  CHECK(r.check(rich, 2) == RiskResult::MaxNotional);
  Order away = o;
  away.px = 100 * kPxScale + 51 * kPxScale / 100;  // 51 bps through
  CHECK(r.check(away, 2) == RiskResult::PriceBand);

  // Throttle: 2 per second, one already used at t=1.
  CHECK(r.check(o, 2) == RiskResult::Ok);
  CHECK(r.check(o, 3) == RiskResult::Throttle);
  CHECK(r.check(o, 1'000'000'003) == RiskResult::Ok);  // refilled after 1 s

  // Position limits count open orders, not just fills.
  r.on_fill(3, Side::Buy, 300);
  CHECK(r.position(3) == 300 && r.open_buy(3) == 0);
  Order buy = o;
  buy.qty = 400;  // fits notional: 40k
  CHECK(r.check(buy, 3'000'000'000) == RiskResult::Ok);       // 300 + 400 open
  CHECK(r.check(buy, 4'000'000'000) == RiskResult::Ok);       // 300 + 800 open
  CHECK(r.check(buy, 5'000'000'000) == RiskResult::Ok);           // 300 + 1200 open = 1500, at the limit
  CHECK(r.check(buy, 6'000'000'000) == RiskResult::MaxPosition);  // 300 + 1200 + 400 > 1500
  r.on_release(3, Side::Buy, 400);
  CHECK(r.open_buy(3) == 800);

  r.kill();
  CHECK(r.check(o, 9'000'000'000) == RiskResult::KillSwitch);
  r.rearm();
  CHECK(r.check(o, 9'000'000'000) == RiskResult::Ok);
}

void test_instrument_limit() {
  FakeTransport tr;
  RiskEngine risk(loose());
  Gw gw(tr, risk, 0, 1000);
  for (size_t i = 0; i < RiskEngine::kMaxSyms; ++i) gw.add_instrument("S" + std::to_string(i), 100 * kPxScale);
  bool threw = false;
  try {
    gw.add_instrument("ONE-TOO-MANY", 100 * kPxScale);
  } catch (const std::length_error&) {
    threw = true;
  }
  CHECK(threw);
  CHECK(risk.position(0) == 0 && risk.open_buy(0) == 0 && risk.open_sell(0) == 0);  // risk state intact
}

void test_fix_encoding() {
  FixTemplate t;
  t.begin("D", "ARBENGINE", "BROKER");
  auto s_id = t.add_slot(11, 20);
  t.add_static(55, "EQ1");
  t.add_static(54, "1");
  auto s_qty = t.add_slot(38, 9);
  auto s_px = t.add_slot(44, 13);
  t.finish();
  t.put_uint(s_id, 1234567);
  t.put_uint(s_qty, 250);
  t.put_price(s_px, 101 * kPxScale + 2500);  // 101.25
  t.put_uint(t.seq_slot(), 42);
  t.put_time(t.time_slot(), 1'764'633'600'123'000'000ull);  // 2025-12-02 00:00:00.123 UTC
  std::string m(t.seal());

  CHECK(fix_frame(m.data(), m.size()) == long(m.size()));
  CHECK(fix_frame(m.data(), m.size() - 1) == 0);  // incomplete
  CHECK(fix_frame("garbage-garbage-garbage", 23) == -1);
  CHECK(fix_checksum_ok(m));

  FixMsg p;
  CHECK(p.parse(m));
  CHECK(p.type() == "D");
  CHECK(p.get_uint(11) == 1234567);
  CHECK(p.get_int(38) == 250);
  CHECK(p.get_price(44) == 101 * kPxScale + 2500);
  CHECK(p.get_uint(34) == 42);
  CHECK(p.get(52) == "20251202-00:00:00.123");

  // BodyLength: bytes from after "9=...|" up to and including the SOH before "10=".
  const size_t body_start = m.find('\x01', m.find("9=")) + 1;
  const size_t body_end = m.rfind("10=");
  CHECK(p.get_uint(9) == body_end - body_start);

  // Re-patching changes the content and keeps the frame valid.
  t.put_uint(s_qty, 7);
  std::string m2(t.seal());
  CHECK(m2.size() == m.size() && fix_checksum_ok(m2));

#ifdef OG_HAVE_QUICKFIX
  // A second opinion: QuickFIX validates body length and checksum on parse.
  std::string id, err;
  double px = 0;
  int qty = 0;
  const bool ok = qf_parse(m, &id, &px, &qty, &err);
  if (!ok) fprintf(stderr, "QuickFIX rejected our message: %s\n", err.c_str());
  CHECK(ok && id == "00000000000001234567" && px == 101.25 && qty == 250);
#endif
}

void test_gateway() {
  FakeTransport tr;
  RiskEngine risk(loose());
  Gw gw(tr, risk, 0, 1000);
  const uint16_t s = gw.add_instrument("EQ1", 100 * kPxScale);

  const uint64_t id = gw.send_ioc(s, Side::Buy, 100, 100 * kPxScale, rdtsc());
  CHECK(id == 1001 && tr.sent.size() == 1);
  FixMsg m = tr.last();
  CHECK(m.type() == "D" && m.get_uint(11) == 1001 && m.get_int(38) == 100 && m.get_char(54) == '1');
  CHECK(m.get_char(59) == '3');  // IOC
  CHECK(risk.open_buy(s) == 100);

  const Order* o = gw.find(id);
  CHECK(o && o->t_signal <= o->t_risk && o->t_risk <= o->t_encoded && o->t_encoded <= o->t_sent);

  exec_report(gw, id, '0');
  CHECK(o->state == OrdState::New && o->t_ack != 0);
  exec_report(gw, id, 'F', 60);
  CHECK(o->state == OrdState::PartiallyFilled && risk.position(s) == 60);
  exec_report(gw, id, '4');  // IOC remainder expires
  CHECK(o->state == OrdState::Canceled && risk.open_buy(s) == 0);

  // Risk refusal sends nothing.
  const uint64_t bad = gw.send_ioc(s, Side::Buy, 100, 120 * kPxScale, rdtsc());
  CHECK(bad == 0 && tr.sent.size() == 1 && gw.risk_rejects() == 1);

  // Cancel: 35=F carrying the original id in 41; the ack comes back keyed on 41.
  const uint64_t id2 = gw.send_ioc(s, Side::Sell, 50, 100 * kPxScale, rdtsc());
  exec_report(gw, id2, '0');
  CHECK(gw.cancel(id2));
  FixMsg c = tr.last();
  CHECK(c.type() == "F" && c.get_uint(41) == id2 && c.get_char(54) == '2');
  CHECK(!gw.cancel(id2));  // already pending
  exec_report(gw, c.get_uint(11), '4', 0, "", id2);
  CHECK(gw.find(id2)->state == OrdState::Canceled && risk.open_sell(s) == 0);

  exec_report(gw, 999'999, '0');
  CHECK(gw.unknown_ids() == 1);
  exec_report(gw, id, 'F', 10);  // fill on a canceled order
  CHECK(gw.protocol_errors() == 1);

  // Sequence numbers increase by one per message.
  for (size_t i = 0; i < tr.sent.size(); ++i) {
    FixMsg x;
    x.parse(tr.sent[i]);
    CHECK(x.get_uint(34) == i + 1);
  }
}

// Canceling an order the venue hasn't acked yet (a timeout on a silent venue does this).
void test_cancel_before_ack() {
  FakeTransport tr;
  RiskEngine risk(loose());
  Gw gw(tr, risk, 0, 1000);
  const uint16_t s = gw.add_instrument("EQ1", 100 * kPxScale);

  const uint64_t a = gw.send_ioc(s, Side::Buy, 100, 100 * kPxScale, rdtsc());
  CHECK(gw.cancel(a));
  CHECK(gw.find(a)->state == OrdState::PendingCancel);
  CHECK(!gw.cancel(a) && tr.sent.size() == 2);  // no second cancel on the wire
  exec_report(gw, a, '8');                      // the venue rejects the order itself
  CHECK(gw.find(a)->state == OrdState::Rejected && risk.open_buy(s) == 0);

  const uint64_t b = gw.send_ioc(s, Side::Buy, 100, 100 * kPxScale, rdtsc());
  CHECK(gw.cancel(b));
  FixMsg c = tr.last();
  {  // venue: too late to cancel
    FixTemplate t;
    t.begin("9", "THEM", "ME");
    t.add_static(11, (long long)c.get_uint(11));
    t.add_static(41, (long long)b);
    t.finish();
    std::string raw(t.seal());
    FixMsg m;
    m.parse(raw);
    gw.on_message(m);
  }
  exec_report(gw, b, 'F', 100);
  CHECK(gw.find(b)->state == OrdState::Filled && risk.position(s) == 100 && risk.open_buy(s) == 0);
  CHECK(gw.protocol_errors() == 0);
}

struct Pair {
  FakeTransport ta, tb;
  RiskEngine ra{loose()}, rb{loose()};
  Gw a{ta, ra, 0, 1000}, b{tb, rb, 1, 2000};
  uint16_t sa, sb;
  LegManager<Gw, Gw> lm;
  explicit Pair(HedgePolicy p = {})
      : sa(a.add_instrument("EQ1", 100 * kPxScale)), sb(b.add_instrument("EQ1-PERP", 100 * kPxScale)),
        lm(a, b, sa, sb, p) {
    a.set_listener(&lm);
    b.set_listener(&lm);
  }
};

void test_leg_manager_hedges() {
  Pair p;
  CHECK(p.lm.on_signal(Side::Buy, 100, 100 * kPxScale, 100 * kPxScale, rdtsc()));
  const uint64_t entry = p.ta.last().get_uint(11);
  exec_report(p.a, entry, '0');
  exec_report(p.a, entry, 'F', 100);
  CHECK(p.lm.pos_a() == 100);
  CHECK(p.tb.sent.size() == 1);
  FixMsg h = p.tb.last();
  CHECK(h.type() == "D" && h.get_char(54) == '2' && h.get_int(38) == 100);  // sell the perp
  CHECK(h.get_price(44) < 100 * kPxScale);                                  // priced through the market
  exec_report(p.b, h.get_uint(11), 'F', 100);
  CHECK(p.lm.net_exposure() == 0 && p.lm.stats().hedged == 1 && !p.lm.busy());
  CHECK(p.lm.fill_to_hedge_ticks().size() == 1);
}

void test_leg_manager_leg_out_unwind() {
  Pair p;  // default policy: one retry, then unwind
  p.lm.on_signal(Side::Buy, 100, 100 * kPxScale, 100 * kPxScale, rdtsc());
  const uint64_t entry = p.ta.last().get_uint(11);
  exec_report(p.a, entry, 'F', 100);

  const uint64_t h1 = p.tb.last().get_uint(11);
  const int64_t px1 = p.tb.last().get_price(44);
  exec_report(p.b, h1, '8');  // venue rejects the hedge
  CHECK(p.lm.stats().leg_outs == 1 && p.lm.stats().retries == 1);
  CHECK(p.tb.sent.size() == 2);
  const uint64_t h2 = p.tb.last().get_uint(11);
  CHECK(p.tb.last().get_price(44) < px1);  // retry is priced wider

  exec_report(p.b, h2, 'F', 30);  // partial
  exec_report(p.b, h2, '4');      // rest expires
  CHECK(p.lm.stats().leg_outs == 2);
  CHECK(p.ta.sent.size() == 2);  // unwind went to leg A
  FixMsg u = p.ta.last();
  CHECK(u.get_char(54) == '2' && u.get_int(38) == 70);  // sell back what is unhedged
  CHECK(p.lm.net_exposure() == 70);
  exec_report(p.a, u.get_uint(11), 'F', 70);
  CHECK(p.lm.net_exposure() == 0 && p.lm.stats().unwound == 1 && !p.lm.busy());
}

void test_leg_manager_timeout_and_kill() {
  HedgePolicy pol;
  pol.hedge_timeout_ns = 1'000'000;
  Pair p(pol);
  p.lm.on_signal(Side::Sell, 100, 100 * kPxScale, 100 * kPxScale, rdtsc());
  exec_report(p.a, p.ta.last().get_uint(11), 'F', 100);
  const uint64_t h = p.tb.last().get_uint(11);
  p.lm.poll(mono_ns() + 2'000'000);  // venue silent past the timeout
  CHECK(p.lm.stats().timeouts == 1);
  CHECK(p.tb.last().type() == "F" && p.tb.last().get_uint(41) == h);
  p.lm.poll(mono_ns() + 4'000'000);
  CHECK(p.lm.stats().timeouts == 1);  // one cancel per hedge, not one per poll

  // Soft kill blocks entries only.
  p.lm.halt_entries();
  CHECK(!p.lm.on_signal(Side::Buy, 100, 100 * kPxScale, 100 * kPxScale, rdtsc()));
  CHECK(p.lm.stats().halted == 1);

  // Hard kill on B: a new hedge can't be sent, so it goes straight to unwind.
  Pair q;
  q.rb.kill();
  q.lm.on_signal(Side::Buy, 100, 100 * kPxScale, 100 * kPxScale, rdtsc());
  exec_report(q.a, q.ta.last().get_uint(11), 'F', 100);
  CHECK(q.tb.sent.empty());
  CHECK(q.ta.sent.size() == 2 && q.ta.last().get_char(54) == '2');
}

// Once a hedge has legged out and the unwind is in flight, the old hedge order must not
// be "timed out" (and a cancel attempted) on every poll.
void test_leg_manager_no_timeout_while_unwinding() {
  HedgePolicy pol;
  pol.hedge_timeout_ns = 1'000'000;
  pol.max_retries = 0;
  Pair p(pol);
  p.lm.on_signal(Side::Buy, 100, 100 * kPxScale, 100 * kPxScale, rdtsc());
  exec_report(p.a, p.ta.last().get_uint(11), 'F', 100);
  exec_report(p.b, p.tb.last().get_uint(11), '8');  // hedge rejected: unwind on A
  CHECK(p.ta.sent.size() == 2 && p.lm.busy());
  p.lm.poll(mono_ns() + 2'000'000);
  p.lm.poll(mono_ns() + 3'000'000);
  CHECK(p.lm.stats().timeouts == 0);
  CHECK(p.tb.sent.size() == 1);  // nothing more sent on B
  exec_report(p.a, p.ta.last().get_uint(11), 'F', 100);
  CHECK(p.lm.net_exposure() == 0 && !p.lm.busy());
}

void test_spsc() {
  SpscRing<int, 4> r;
  CHECK(r.try_push(1) && r.try_push(2) && r.try_push(3) && r.try_push(4));
  CHECK(!r.try_push(5));
  int v = 0;
  CHECK(r.try_pop(v) && v == 1);

  static SpscRing<uint64_t, 1024> q;
  constexpr uint64_t n = 1'000'000;
  std::thread prod([] {
    for (uint64_t i = 1; i <= n; ++i)
      while (!q.try_push(i)) {
      }
  });
  uint64_t sum = 0, last = 0, x;
  bool ordered = true;
  for (uint64_t got = 0; got < n;) {
    if (q.try_pop(x)) {
      ordered &= x == last + 1;
      last = x;
      sum += x;
      ++got;
    }
  }
  prod.join();
  CHECK(ordered && sum == n * (n + 1) / 2);
}

int main() {
  test_state_machine();
  test_late_ack_after_fill();
  test_risk();
  test_instrument_limit();
  test_fix_encoding();
  test_gateway();
  test_cancel_before_ack();
  test_leg_manager_hedges();
  test_leg_manager_leg_out_unwind();
  test_leg_manager_timeout_and_kill();
  test_leg_manager_no_timeout_while_unwinding();
  test_spsc();
  printf("%d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
