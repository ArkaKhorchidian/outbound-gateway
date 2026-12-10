#pragma once
// Inline pre-trade risk. Runs on the order's own path, before any byte goes
// out, so it must be branch-light and allocation-free. All state is flat
// arrays indexed by instrument.
#include <array>
#include <atomic>
#include <cstdint>

#include "og/order.hpp"

namespace og {

enum class RiskResult : uint8_t { Ok, KillSwitch, MaxQty, MaxNotional, NoRefPrice, PriceBand, MaxPosition, Throttle };

inline const char* to_string(RiskResult r) noexcept {
  switch (r) {
    case RiskResult::Ok: return "Ok";
    case RiskResult::KillSwitch: return "KillSwitch";
    case RiskResult::MaxQty: return "MaxQty";
    case RiskResult::MaxNotional: return "MaxNotional";
    case RiskResult::NoRefPrice: return "NoRefPrice";
    case RiskResult::PriceBand: return "PriceBand";
    case RiskResult::MaxPosition: return "MaxPosition";
    case RiskResult::Throttle: return "Throttle";
  }
  return "?";
}

struct RiskLimits {
  int64_t max_order_qty = 10'000;
  int64_t max_notional = 1'000'000 * kPxScale;  // qty * px, in fixed-point price units
  int64_t price_band_bps = 50;                  // limit price vs reference price
  int64_t max_position = 50'000;                // per instrument, counting open orders
  int64_t max_msgs_per_sec = 500;               // token bucket, 1 s burst
};

class RiskEngine {
 public:
  static constexpr size_t kMaxSyms = 256;

  explicit RiskEngine(RiskLimits l = {}) : lim_(l), tokens_(capacity()) {}

  void set_ref_price(uint16_t sym, int64_t px) noexcept { ref_px_[sym] = px; }
  int64_t ref_price(uint16_t sym) const noexcept { return ref_px_[sym]; }

  // Hot path. On Ok, the order's quantity is reserved as open exposure until
  // on_fill / on_release hand it back.
  RiskResult check(const Order& o, uint64_t now_ns) noexcept {
    if (killed_.load(std::memory_order_relaxed)) [[unlikely]] return RiskResult::KillSwitch;
    if (o.qty <= 0 || o.qty > lim_.max_order_qty) return RiskResult::MaxQty;
    if (o.qty * o.px > lim_.max_notional) return RiskResult::MaxNotional;

    const int64_t ref = ref_px_[o.sym];
    if (ref <= 0) return RiskResult::NoRefPrice;
    const int64_t diff = o.px > ref ? o.px - ref : ref - o.px;
    if (diff * 10'000 > lim_.price_band_bps * ref) return RiskResult::PriceBand;

    Pos& p = pos_[o.sym];
    if (o.side == Side::Buy) {
      if (p.position + p.open_buy + o.qty > lim_.max_position) return RiskResult::MaxPosition;
    } else {
      if (p.position - p.open_sell - o.qty < -lim_.max_position) return RiskResult::MaxPosition;
    }

    if (!take_token(now_ns)) return RiskResult::Throttle;

    (o.side == Side::Buy ? p.open_buy : p.open_sell) += o.qty;
    return RiskResult::Ok;
  }

  void on_fill(uint16_t sym, Side s, int64_t q) noexcept {
    Pos& p = pos_[sym];
    if (s == Side::Buy) {
      p.open_buy -= q;
      p.position += q;
    } else {
      p.open_sell -= q;
      p.position -= q;
    }
  }

  // Order is done (canceled, expired, rejected) with `leaves` unfilled.
  void on_release(uint16_t sym, Side s, int64_t leaves) noexcept {
    (s == Side::Buy ? pos_[sym].open_buy : pos_[sym].open_sell) -= leaves;
  }

  // Hard kill: every order is refused until rearm(). Safe to call from any
  // thread (an operator console, a watchdog).
  void kill() noexcept { killed_.store(true, std::memory_order_release); }
  void rearm() noexcept { killed_.store(false, std::memory_order_release); }
  bool killed() const noexcept { return killed_.load(std::memory_order_acquire); }

  int64_t position(uint16_t sym) const noexcept { return pos_[sym].position; }
  int64_t open_buy(uint16_t sym) const noexcept { return pos_[sym].open_buy; }
  int64_t open_sell(uint16_t sym) const noexcept { return pos_[sym].open_sell; }

 private:
  static constexpr int64_t kToken = 1'000'000'000;  // one message, in nano-tokens
  int64_t capacity() const noexcept { return lim_.max_msgs_per_sec * kToken; }

  bool take_token(uint64_t now) noexcept {
    uint64_t elapsed = now - last_ns_;
    if (elapsed > 1'000'000'000ull) elapsed = 1'000'000'000ull;
    last_ns_ = now;
    tokens_ += int64_t(elapsed) * lim_.max_msgs_per_sec;
    if (tokens_ > capacity()) tokens_ = capacity();
    if (tokens_ < kToken) return false;
    tokens_ -= kToken;
    return true;
  }

  struct Pos {
    int64_t position = 0, open_buy = 0, open_sell = 0;
  };

  RiskLimits lim_;
  std::atomic<bool> killed_{false};
  std::array<int64_t, kMaxSyms> ref_px_{};
  std::array<Pos, kMaxSyms> pos_{};
  int64_t tokens_;
  uint64_t last_ns_ = 0;
};

}  // namespace og
