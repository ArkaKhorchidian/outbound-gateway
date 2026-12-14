#pragma once
// Internal order model and lifecycle state machine. Every venue speaks its own
// protocol, but every order inside the engine goes through this one model.
#include <cstdint>

namespace og {

inline constexpr int64_t kPxScale = 10'000;  // prices are fixed point, 4 decimals

enum class Side : uint8_t { Buy = 1, Sell = 2 };
inline Side opposite(Side s) noexcept { return s == Side::Buy ? Side::Sell : Side::Buy; }
inline int64_t signed_qty(Side s, int64_t q) noexcept { return s == Side::Buy ? q : -q; }

enum class OrdState : uint8_t { PendingNew, New, PartiallyFilled, Filled, PendingCancel, Canceled, Rejected };

enum class OrdEvent : uint8_t {
  Ack,           // venue accepted the order
  Fill,          // partial or full execution
  CancelSent,    // we asked to cancel
  CancelAck,     // venue confirmed our cancel
  CancelReject,  // venue refused our cancel (usually: already filled)
  Reject,        // venue rejected the order
  Expired,       // venue canceled it on its own (IOC remainder, session end)
};

inline const char* to_string(OrdState s) noexcept {
  switch (s) {
    case OrdState::PendingNew: return "PendingNew";
    case OrdState::New: return "New";
    case OrdState::PartiallyFilled: return "PartiallyFilled";
    case OrdState::Filled: return "Filled";
    case OrdState::PendingCancel: return "PendingCancel";
    case OrdState::Canceled: return "Canceled";
    case OrdState::Rejected: return "Rejected";
  }
  return "?";
}

struct Order {
  uint64_t id = 0;   // ClOrdID
  uint16_t sym = 0;  // index into the gateway's instrument table
  uint8_t leg = 0;   // which gateway sent it
  Side side = Side::Buy;
  OrdState state = OrdState::PendingNew;
  int64_t qty = 0;
  int64_t px = 0;  // limit price, fixed point
  int64_t filled = 0;

  // TSC timestamps for every hop on the outbound path.
  uint64_t t_signal = 0;   // strategy decided
  uint64_t t_risk = 0;     // pre-trade checks done
  uint64_t t_encoded = 0;  // order fields written into the FIX template
  uint64_t t_sent = 0;     // write() returned: bytes are in the kernel
  uint64_t t_ack = 0;      // venue ack read off the socket
  uint64_t t_first_fill = 0;

  bool terminal() const noexcept {
    return state == OrdState::Filled || state == OrdState::Canceled || state == OrdState::Rejected;
  }
  int64_t leaves() const noexcept { return terminal() ? 0 : qty - filled; }
};

// Applies one event. Returns false and leaves the order unchanged if the event
// is illegal in the current state, which callers log as a venue protocol error.
inline bool apply(Order& o, OrdEvent ev, int64_t last_qty = 0) noexcept {
  using S = OrdState;
  auto fill = [&]() {
    if (last_qty <= 0 || o.filled + last_qty > o.qty) return false;  // overfill is never accepted
    o.filled += last_qty;
    return true;
  };

  switch (o.state) {
    case S::PendingNew:
      switch (ev) {
        case OrdEvent::Ack: o.state = S::New; return true;
        case OrdEvent::Reject: o.state = S::Rejected; return true;
        case OrdEvent::Expired: o.state = S::Canceled; return true;
        case OrdEvent::CancelSent: o.state = S::PendingCancel; return true;  // e.g. no ack before a timeout
        case OrdEvent::Fill:  // fills can overtake the ack
          if (!fill()) return false;
          o.state = o.filled == o.qty ? S::Filled : S::PartiallyFilled;
          return true;
        default: return false;
      }
    case S::New:
    case S::PartiallyFilled:
      switch (ev) {
        case OrdEvent::Fill:
          if (!fill()) return false;
          o.state = o.filled == o.qty ? S::Filled : S::PartiallyFilled;
          return true;
        case OrdEvent::CancelSent: o.state = S::PendingCancel; return true;
        case OrdEvent::CancelAck:
        case OrdEvent::Expired: o.state = S::Canceled; return true;
        case OrdEvent::Ack: return true;  // duplicate ack, or the ack arriving after a fill that overtook it
        default: return false;
      }
    case S::PendingCancel:
      switch (ev) {
        case OrdEvent::CancelAck:
        case OrdEvent::Expired: o.state = S::Canceled; return true;
        case OrdEvent::CancelReject: o.state = o.filled ? S::PartiallyFilled : S::New; return true;
        case OrdEvent::Reject: o.state = S::Rejected; return true;  // canceled before the ack, then rejected
        case OrdEvent::Ack: return true;  // late ack while our cancel is in flight
        case OrdEvent::Fill:              // fill raced our cancel
          if (!fill()) return false;
          if (o.filled == o.qty) o.state = S::Filled;
          return true;
        default: return false;
      }
    case S::Filled:
      // A fill can overtake the ack and complete the order; the ack that follows is harmless.
      return ev == OrdEvent::Ack;
    case S::Canceled:
    case S::Rejected:
      return false;  // terminal
  }
  return false;
}

}  // namespace og
