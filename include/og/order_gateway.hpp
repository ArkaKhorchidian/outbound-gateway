#pragma once
// Order gateway: turns a trading decision into bytes on the wire, and venue
// execution reports back into order state.
//
//   signal -> risk check -> patch template fields -> seq + checksum + write()
//
// Every hop is timestamped on the order itself, so latency is measured on
// real orders, not in a separate benchmark.
//
// Transport is a template parameter: FixSession in production, a recording
// fake in the tests.
#include <deque>
#include <stdexcept>
#include <string>
#include <vector>

#include "og/clock.hpp"
#include "og/fix_parser.hpp"
#include "og/fix_template.hpp"
#include "og/order.hpp"
#include "og/risk.hpp"

namespace og {

struct GatewayListener {
  virtual ~GatewayListener() = default;
  virtual void on_ack(const Order&) {}
  virtual void on_fill(const Order&, int64_t /*last_qty*/, int64_t /*last_px*/) {}
  virtual void on_done(const Order&) {}  // filled, canceled, expired or rejected
  virtual void on_risk_reject(const Order&, RiskResult) {}
};

template <class Transport>
class OrderGateway {
 public:
  OrderGateway(Transport& t, RiskEngine& r, uint8_t leg, uint64_t id_base)
      : tr_(t), risk_(r), leg_(leg), id_base_(id_base), next_id_(id_base + 1),
        next_cancel_id_(id_base + 900'000'000'000ull) {}

  void set_listener(GatewayListener* l) { listener_ = l; }

  // Builds the order templates for one instrument. Done once, at startup.
  uint16_t add_instrument(std::string_view symbol, int64_t ref_px) {
    // The risk engine keeps flat per-instrument arrays; an index past them would write into
    // its other state (instrument 256's reference price landed in instrument 0's position).
    if (inst_.size() >= RiskEngine::kMaxSyms) throw std::length_error("OrderGateway: too many instruments");
    const uint16_t idx = uint16_t(inst_.size());
    Instrument& in = inst_.emplace_back();
    in.symbol = std::string(symbol);
    for (int s = 0; s < 2; ++s) {
      FixTemplate& t = s == 0 ? in.buy : in.sell;
      t = tr_.make_template("D");
      in.s_clordid = t.add_slot(11, 20);
      t.add_static(21, "1");  // HandlInst: automated, private
      t.add_static(55, symbol);
      t.add_static(54, s == 0 ? "1" : "2");
      in.s_qty = t.add_slot(38, 9);
      t.add_static(40, "2");  // OrdType: limit
      in.s_px = t.add_slot(44, 13);
      t.add_static(59, "3");  // TimeInForce: immediate-or-cancel
      in.s_transact = t.add_slot(60, FixTemplate::kTimeWidth);
      t.finish();
    }
    in.cancel = tr_.make_template("F");
    in.c_clordid = in.cancel.add_slot(11, 20);
    in.c_orig = in.cancel.add_slot(41, 20);
    in.cancel.add_static(55, symbol);
    in.c_side = in.cancel.add_slot(54, 1);
    in.c_qty = in.cancel.add_slot(38, 9);
    in.c_transact = in.cancel.add_slot(60, FixTemplate::kTimeWidth);
    in.cancel.finish();
    risk_.set_ref_price(idx, ref_px);
    return idx;
  }

  // Hot path. Returns the order id, or 0 if risk refused it.
  uint64_t send_ioc(uint16_t sym, Side side, int64_t qty, int64_t px, uint64_t t_signal) noexcept {
    Order& o = orders_.emplace_back();
    o.id = next_id_++;
    o.sym = sym;
    o.leg = leg_;
    o.side = side;
    o.qty = qty;
    o.px = px;
    o.t_signal = t_signal;

    const RiskResult rr = risk_.check(o, mono_ns());
    o.t_risk = rdtsc();
    if (rr != RiskResult::Ok) [[unlikely]] {
      o.state = OrdState::Rejected;
      ++risk_rejects_;
      if (listener_) listener_->on_risk_reject(o, rr);
      return 0;
    }

    Instrument& in = inst_[sym];
    FixTemplate& t = side == Side::Buy ? in.buy : in.sell;
    const uint64_t now_wall = wall_ns();
    t.put_uint(in.s_clordid, o.id);
    t.put_uint(in.s_qty, uint64_t(qty));
    t.put_price(in.s_px, px);
    t.put_time(in.s_transact, now_wall);
    o.t_encoded = rdtsc();

    if (!tr_.send(t, now_wall)) [[unlikely]] {
      risk_.on_release(sym, side, qty);
      o.state = OrdState::Rejected;
      if (listener_) listener_->on_done(o);
      return 0;
    }
    o.t_sent = rdtsc();
    return o.id;
  }

  bool cancel(uint64_t id) noexcept {
    Order* o = find_mut(id);
    if (!o || o->terminal() || o->state == OrdState::PendingCancel) return false;
    Instrument& in = inst_[o->sym];
    const uint64_t now_wall = wall_ns();
    in.cancel.put_uint(in.c_clordid, next_cancel_id_++);
    in.cancel.put_uint(in.c_orig, o->id);
    in.cancel.put_char(in.c_side, o->side == Side::Buy ? '1' : '2');
    in.cancel.put_uint(in.c_qty, uint64_t(o->qty));
    in.cancel.put_time(in.c_transact, now_wall);
    if (!tr_.send(in.cancel, now_wall)) return false;
    apply(*o, OrdEvent::CancelSent);
    return true;
  }

  // Execution reports (35=8) and cancel rejects (35=9).
  void on_message(const FixMsg& m) {
    const std::string_view type = m.type();
    // Responses to our cancels carry the original id in 41; everything else in 11.
    Order* o = find_mut(m.has(41) ? m.get_uint(41) : m.get_uint(11));
    if (!o) {
      ++unknown_;
      return;
    }
    if (type == "9") {
      if (!apply(*o, OrdEvent::CancelReject)) ++protocol_errors_;
      return;
    }
    if (type != "8") return;

    const uint64_t now = rdtsc();
    switch (m.get_char(150)) {
      case '0':  // New
        if (!o->t_ack) o->t_ack = now;
        if (!apply(*o, OrdEvent::Ack)) ++protocol_errors_;
        if (listener_) listener_->on_ack(*o);
        break;
      case 'F': {  // Trade
        const int64_t lq = m.get_int(32);
        const int64_t lp = m.get_price(31);
        if (!apply(*o, OrdEvent::Fill, lq)) {
          ++protocol_errors_;
          break;
        }
        if (!o->t_first_fill) o->t_first_fill = now;
        risk_.on_fill(o->sym, o->side, lq);
        if (listener_) listener_->on_fill(*o, lq, lp);
        if (o->terminal() && listener_) listener_->on_done(*o);
        break;
      }
      case '4':  // Canceled: ours, or the IOC remainder expiring
      case 'C': {
        const int64_t leaves = o->leaves();
        const OrdEvent ev = o->state == OrdState::PendingCancel ? OrdEvent::CancelAck : OrdEvent::Expired;
        if (!apply(*o, ev)) {
          ++protocol_errors_;
          break;
        }
        risk_.on_release(o->sym, o->side, leaves);
        if (listener_) listener_->on_done(*o);
        break;
      }
      case '8': {  // Rejected
        const int64_t leaves = o->leaves();
        if (!apply(*o, OrdEvent::Reject)) {
          ++protocol_errors_;
          break;
        }
        risk_.on_release(o->sym, o->side, leaves);
        if (listener_) listener_->on_done(*o);
        break;
      }
      default: break;
    }
  }

  const Order* find(uint64_t id) const noexcept {
    if (id <= id_base_ || id - id_base_ > orders_.size()) return nullptr;
    return &orders_[id - id_base_ - 1];
  }
  const std::deque<Order>& orders() const noexcept { return orders_; }
  const std::string& symbol(uint16_t sym) const { return inst_[sym].symbol; }
  RiskEngine& risk() noexcept { return risk_; }
  uint64_t risk_rejects() const noexcept { return risk_rejects_; }
  uint64_t protocol_errors() const noexcept { return protocol_errors_; }
  uint64_t unknown_ids() const noexcept { return unknown_; }

 private:
  Order* find_mut(uint64_t id) noexcept { return const_cast<Order*>(find(id)); }

  struct Instrument {
    std::string symbol;
    FixTemplate buy, sell, cancel;
    FixTemplate::Slot s_clordid = 0, s_qty = 0, s_px = 0, s_transact = 0;
    FixTemplate::Slot c_clordid = 0, c_orig = 0, c_side = 0, c_qty = 0, c_transact = 0;
  };

  Transport& tr_;
  RiskEngine& risk_;
  GatewayListener* listener_ = nullptr;
  uint8_t leg_;
  uint64_t id_base_, next_id_, next_cancel_id_;
  std::vector<Instrument> inst_;
  std::deque<Order> orders_;  // deque: references stay valid as orders are added
  uint64_t risk_rejects_ = 0, protocol_errors_ = 0, unknown_ = 0;
};

}  // namespace og
