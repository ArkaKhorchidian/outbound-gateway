#pragma once
// Two-leg execution: enter on leg A, hedge every fill on leg B at once, and
// handle the case that matters most in cross-venue arbitrage: leg A filled
// and leg B did not ("leg-out").
//
// Policy on a leg-out:
//   1. retry the hedge on B with a wider price, up to max_retries times;
//   2. if B still won't fill, unwind the unhedged quantity on A;
//   3. if the unwind doesn't complete either, raise an alert and stop:
//      a human has to look at it.
//
// A silent venue is a leg-out too: a hedge with no answer after
// hedge_timeout_ns is canceled, and its cancel feeds back into step 1.
//
// Exposure assumes a 1:1 hedge ratio between the two instruments.
#include <cstdio>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "og/clock.hpp"
#include "og/order.hpp"
#include "og/order_gateway.hpp"

namespace og {

struct HedgePolicy {
  int64_t hedge_cross_bps = 10;   // how far through the reference price the hedge is priced
  int max_retries = 1;
  int64_t retry_cross_bps = 30;
  int64_t unwind_cross_bps = 30;
  uint64_t hedge_timeout_ns = 50'000'000;
};

struct PairStats {
  uint64_t signals = 0, halted = 0, entry_rejects = 0, entry_fills = 0;
  uint64_t hedged = 0, leg_outs = 0, retries = 0, unwound = 0, timeouts = 0, alerts = 0;
};

template <class GwA, class GwB>
class LegManager : public GatewayListener {
 public:
  using Log = std::function<void(const std::string&)>;
  static constexpr uint8_t kLegA = 0, kLegB = 1;

  LegManager(GwA& a, GwB& b, uint16_t sym_a, uint16_t sym_b, HedgePolicy p = {})
      : a_(a), b_(b), sym_a_(sym_a), sym_b_(sym_b), pol_(p) {}

  void set_log(Log l) { log_ = std::move(l); }

  // Strategy entry point: trade `qty` on A at px_a; hedges go to B around ref_px_b.
  bool on_signal(Side side, int64_t qty, int64_t px_a, int64_t ref_px_b, uint64_t t_signal) {
    ++st_.signals;
    if (halted_) {
      ++st_.halted;
      return false;
    }
    px_a_ = px_a;
    ref_b_ = ref_px_b;
    const uint64_t id = a_.send_ioc(sym_a_, side, qty, px_a, t_signal);
    if (!id) {
      ++st_.entry_rejects;
      return false;
    }
    entries_.emplace(id, true);
    return true;
  }

  // Soft kill: no new entries; hedges and unwinds in flight still complete,
  // because they reduce exposure.
  void halt_entries() { halted_ = true; }
  bool halted() const { return halted_; }

  // Call on every loop iteration: cancels hedges the venue has not answered.
  void poll(uint64_t now_mono) {
    for (Hedge& h : hedges_) {
      if (!h.active || !h.b_id || h.cancel_sent) continue;
      // After a leg-out the hedge order is already done and the hedge waits on its unwind on A:
      // there is nothing left on B to time out.
      if (const Order* bo = b_.find(h.b_id); !bo || bo->terminal()) continue;
      if (now_mono - h.sent_ns > pol_.hedge_timeout_ns) {
        ++st_.timeouts;
        h.cancel_sent = b_.cancel(h.b_id);
        say("hedge %llu: no answer after %llu ms, canceling", ull(h.b_id),
            ull(pol_.hedge_timeout_ns / 1'000'000));
      }
    }
  }

  int64_t pos_a() const { return pos_a_; }
  int64_t pos_b() const { return pos_b_; }
  int64_t net_exposure() const { return pos_a_ + pos_b_; }
  bool busy() const {
    for (const Hedge& h : hedges_)
      if (h.active) return true;
    return false;
  }
  const PairStats& stats() const { return st_; }

  // Gap from an entry fill on A to the hedge order leaving on B, per hedge.
  const std::vector<uint64_t>& fill_to_hedge_ticks() const { return fill_to_hedge_; }

  // ---- GatewayListener ----------------------------------------------------

  void on_fill(const Order& o, int64_t lq, int64_t lp) override {
    if (o.leg == kLegA) {
      pos_a_ += signed_qty(o.side, lq);
      if (entries_.count(o.id)) {
        ++st_.entry_fills;
        const uint64_t t_fill = rdtsc();
        Hedge& h = hedges_.emplace_back();
        h.entry_side = o.side;
        h.unhedged = lq;
        say("entry  %llu filled %lld @ %s on A, hedging on B", ull(o.id), (long long)lq, px(lp).c_str());
        send_hedge(hedges_.size() - 1, pol_.hedge_cross_bps);
        if (Hedge& hh = hedges_.back(); hh.b_id) fill_to_hedge_.push_back(b_.find(hh.b_id)->t_sent - t_fill);
      } else if (Hedge* h = by_order(o.id)) {  // unwind fill
        h->unhedged -= lq;
        if (h->unhedged == 0) {
          h->active = false;
          ++st_.unwound;
          say("unwind %llu filled %lld @ %s on A: back to flat", ull(o.id), (long long)lq, px(lp).c_str());
        }
      }
    } else {
      pos_b_ += signed_qty(o.side, lq);
      if (Hedge* h = by_order(o.id)) {
        h->unhedged -= lq;
        if (h->unhedged == 0) {
          h->active = false;
          ++st_.hedged;
          say("hedge  %llu filled %lld @ %s on B: hedged", ull(o.id), (long long)lq, px(lp).c_str());
        }
      }
    }
  }

  void on_done(const Order& o) override {
    Hedge* h = by_order(o.id);
    if (!h || !h->active || h->unhedged == 0) return;
    if (o.leg == kLegB && h->b_id == o.id) {
      ++st_.leg_outs;
      say("LEG-OUT: hedge %llu ended %s with %lld unhedged", ull(o.id), to_string(o.state),
          (long long)h->unhedged);
      const size_t idx = size_t(h - hedges_.data());
      if (h->retries < pol_.max_retries) {
        ++h->retries;
        ++st_.retries;
        send_hedge(idx, pol_.retry_cross_bps);
      } else {
        unwind(idx);
      }
    } else if (o.leg == kLegA && h->unwind_id == o.id) {
      ++st_.alerts;
      h->active = false;
      say("ALERT: unwind %llu ended %s with %lld still open. Manual intervention needed.", ull(o.id),
          to_string(o.state), (long long)h->unhedged);
    }
  }

  void on_risk_reject(const Order& o, RiskResult r) override {
    say("risk refused %s order on leg %c: %s", o.side == Side::Buy ? "buy" : "sell", o.leg == kLegA ? 'A' : 'B',
        to_string(r));
  }

 private:
  struct Hedge {
    Side entry_side = Side::Buy;
    int64_t unhedged = 0;
    uint64_t b_id = 0, unwind_id = 0, sent_ns = 0;
    int retries = 0;
    bool active = true, cancel_sent = false;
  };

  static unsigned long long ull(uint64_t v) { return (unsigned long long)v; }
  static std::string px(int64_t p) {
    char b[32];
    snprintf(b, sizeof b, "%lld.%04lld", (long long)(p / kPxScale), (long long)(p % kPxScale));
    return b;
  }
  static int64_t cross(int64_t ref, Side s, int64_t bps) {
    return s == Side::Buy ? ref + ref * bps / 10'000 : ref - ref * bps / 10'000;
  }

  // Index-based: sending can grow hedges_ and move its elements.
  void send_hedge(size_t idx, int64_t bps) {
    Hedge& h = hedges_[idx];
    const Side s = opposite(h.entry_side);
    const uint64_t id = b_.send_ioc(sym_b_, s, h.unhedged, cross(ref_b_, s, bps), rdtsc());
    if (!id) {  // refused (risk, hard kill, socket): go straight to unwind
      ++st_.leg_outs;
      say("LEG-OUT: hedge could not be sent, unwinding");
      unwind(idx);
      return;
    }
    h.b_id = id;
    h.sent_ns = mono_ns();
    h.cancel_sent = false;
    by_id_[id] = idx;
  }

  void unwind(size_t idx) {
    Hedge& h = hedges_[idx];
    const Side s = opposite(h.entry_side);
    const uint64_t id = a_.send_ioc(sym_a_, s, h.unhedged, cross(px_a_, s, pol_.unwind_cross_bps), rdtsc());
    if (!id) {
      ++st_.alerts;
      h.active = false;
      say("ALERT: could not send unwind for %lld. Manual intervention needed.", (long long)h.unhedged);
      return;
    }
    h.unwind_id = id;
    by_id_[id] = idx;
    say("unwind %llu sent on A for %lld", ull(id), (long long)h.unhedged);
  }

  Hedge* by_order(uint64_t id) {
    auto it = by_id_.find(id);
    return it == by_id_.end() ? nullptr : &hedges_[it->second];
  }

  template <class... Args>
  void say(const char* fmt, Args... args) {
    if (!log_) return;
    char b[256];
    snprintf(b, sizeof b, fmt, args...);
    log_(b);
  }
  void say(const char* s) {
    if (log_) log_(s);
  }

  GwA& a_;
  GwB& b_;
  uint16_t sym_a_, sym_b_;
  HedgePolicy pol_;
  Log log_;
  bool halted_ = false;
  int64_t px_a_ = 0, ref_b_ = 0, pos_a_ = 0, pos_b_ = 0;
  std::vector<Hedge> hedges_;
  std::unordered_map<uint64_t, bool> entries_;
  std::unordered_map<uint64_t, size_t> by_id_;  // hedge or unwind order id -> hedge
  std::vector<uint64_t> fill_to_hedge_;
  PairStats st_;
};

}  // namespace og
