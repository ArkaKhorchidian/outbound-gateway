#pragma once
// Pre-built FIX messages. Each message is laid out once at startup with
// fixed-width slots for the fields that change (ClOrdID, qty, price, seq,
// times). Sending an order only overwrites those slots and recomputes the
// checksum: no allocation, no formatting library, no tag lookup. Because
// every slot is fixed width, BodyLength (tag 9) never changes after build.
//
// Numeric slots are zero-padded ("38=000000100"). FIX allows leading zeros in
// int, qty and price fields, but check each counterparty's spec: a few are
// strict, and for those the slot width can be set per venue.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>

namespace og {

inline constexpr char SOH = '\x01';

class FixTemplate {
 public:
  using Slot = uint8_t;
  static constexpr int kMaxSlots = 16;
  static constexpr int kSeqWidth = 9;
  static constexpr int kTimeWidth = 21;  // YYYYMMDD-HH:MM:SS.sss

  // Starts a message: standard header with MsgSeqNum and SendingTime slots.
  void begin(std::string_view msg_type, std::string_view sender, std::string_view target) {
    blen_ = 0;
    nslots_ = 0;
    len_ = 0;
    add_static(35, msg_type);
    add_static(49, sender);
    add_static(56, target);
    seq_slot_ = add_slot(34, kSeqWidth);
    time_slot_ = add_slot(52, kTimeWidth);
  }

  void add_static(int tag, std::string_view value) {
    blen_ += snprintf(body_ + blen_, sizeof body_ - blen_, "%d=", tag);
    memcpy(body_ + blen_, value.data(), value.size());
    blen_ += value.size();
    body_[blen_++] = SOH;
  }

  void add_static(int tag, long long value) {
    char v[24];
    int n = snprintf(v, sizeof v, "%lld", value);
    add_static(tag, std::string_view(v, size_t(n)));
  }

  Slot add_slot(int tag, uint16_t width) {
    blen_ += snprintf(body_ + blen_, sizeof body_ - blen_, "%d=", tag);
    slots_[nslots_] = {uint16_t(blen_), width};
    memset(body_ + blen_, '0', width);
    blen_ += width;
    body_[blen_++] = SOH;
    return Slot(nslots_++);
  }

  // Lays out the final message: 8=FIX.4.4|9=<len>|<body>10=000|
  void finish() {
    int pre = snprintf(buf_, sizeof buf_, "8=FIX.4.4%c9=%zu%c", SOH, blen_, SOH);
    memcpy(buf_ + pre, body_, blen_);
    for (int i = 0; i < nslots_; ++i) slots_[i].off = uint16_t(slots_[i].off + pre);
    len_ = size_t(pre) + blen_;
    cks_off_ = len_;
    memcpy(buf_ + len_, "10=000\x01", 7);
    len_ += 7;
  }

  // ---- hot path ----------------------------------------------------------

  void put_uint(Slot s, uint64_t v) noexcept {
    char* p = buf_ + slots_[s].off + slots_[s].width;
    for (int i = 0; i < slots_[s].width; ++i) {
      *--p = char('0' + v % 10);
      v /= 10;
    }
  }

  // Fixed-point price (4 decimals) into a slot of width W: W-5 integer digits,
  // a point, 4 decimals. Non-negative prices only.
  void put_price(Slot s, int64_t px) noexcept {
    char* p = buf_ + slots_[s].off + slots_[s].width;
    uint64_t v = uint64_t(px);
    for (int i = 0; i < 4; ++i) {
      *--p = char('0' + v % 10);
      v /= 10;
    }
    *--p = '.';
    for (int i = 0; i < slots_[s].width - 5; ++i) {
      *--p = char('0' + v % 10);
      v /= 10;
    }
  }

  void put_char(Slot s, char c) noexcept { buf_[slots_[s].off] = c; }

  // UTC timestamp. The date-and-seconds part is formatted once per second and
  // reused; only the milliseconds are written every time.
  void put_time(Slot s, uint64_t wall_ns) noexcept {
    const uint64_t sec = wall_ns / 1'000'000'000ull;
    const unsigned ms = unsigned((wall_ns / 1'000'000ull) % 1000);
    if (sec != cached_sec_) [[unlikely]] {
      time_t t = time_t(sec);
      tm g;
      gmtime_r(&t, &g);
      auto two = [](char* d, int v) {
        d[0] = char('0' + v / 10);
        d[1] = char('0' + v % 10);
      };
      const int y = g.tm_year + 1900;
      two(cached_, y / 100);
      two(cached_ + 2, y % 100);
      two(cached_ + 4, g.tm_mon + 1);
      two(cached_ + 6, g.tm_mday);
      cached_[8] = '-';
      two(cached_ + 9, g.tm_hour);
      cached_[11] = ':';
      two(cached_ + 12, g.tm_min);
      cached_[14] = ':';
      two(cached_ + 15, g.tm_sec);
      cached_sec_ = sec;
    }
    char* p = buf_ + slots_[s].off;
    memcpy(p, cached_, 17);
    p[17] = '.';
    p[18] = char('0' + ms / 100);
    p[19] = char('0' + (ms / 10) % 10);
    p[20] = char('0' + ms % 10);
  }

  // Computes the checksum and returns the finished message.
  std::string_view seal() noexcept {
    unsigned sum = 0;
    for (size_t i = 0; i < cks_off_; ++i) sum += static_cast<unsigned char>(buf_[i]);
    sum &= 0xFF;
    buf_[cks_off_ + 3] = char('0' + sum / 100);
    buf_[cks_off_ + 4] = char('0' + (sum / 10) % 10);
    buf_[cks_off_ + 5] = char('0' + sum % 10);
    return {buf_, len_};
  }

  Slot seq_slot() const noexcept { return seq_slot_; }
  Slot time_slot() const noexcept { return time_slot_; }
  std::string_view view() const noexcept { return {buf_, len_}; }

 private:
  struct SlotPos {
    uint16_t off, width;
  };

  char body_[480];
  size_t blen_ = 0;
  char buf_[512];
  size_t len_ = 0;
  size_t cks_off_ = 0;
  SlotPos slots_[kMaxSlots];
  int nslots_ = 0;
  Slot seq_slot_ = 0, time_slot_ = 0;
  uint64_t cached_sec_ = ~0ull;
  char cached_[17];
};

}  // namespace og
