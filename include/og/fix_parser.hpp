#pragma once
// Minimal zero-copy FIX reader: frames a TCP byte stream into messages and
// exposes fields as string_views into the receive buffer.
#include <cstdint>
#include <cstring>
#include <string_view>

#include "og/fix_template.hpp"
#include "og/order.hpp"

namespace og {

// Length of the first complete message in buf, 0 if more bytes are needed,
// -1 if the stream does not start with a valid header.
inline long fix_frame(const char* buf, size_t n) noexcept {
  if (n < 16) return 0;
  if (memcmp(buf, "8=FIX", 5) != 0) return -1;
  const char* p = static_cast<const char*>(memchr(buf, SOH, n));
  if (!p) return 0;
  size_t i = size_t(p - buf) + 1;
  if (i + 2 > n) return 0;
  if (buf[i] != '9' || buf[i + 1] != '=') return -1;
  i += 2;
  size_t body = 0;
  while (i < n && buf[i] != SOH) {
    if (buf[i] < '0' || buf[i] > '9') return -1;
    body = body * 10 + size_t(buf[i] - '0');
    ++i;
  }
  if (i >= n) return 0;
  ++i;
  const size_t total = i + body + 7;  // + "10=xxx\x01"
  return n < total ? 0 : long(total);
}

inline bool fix_checksum_ok(std::string_view m) noexcept {
  if (m.size() < 7) return false;
  unsigned s = 0;
  for (size_t i = 0; i + 7 < m.size(); ++i) s += static_cast<unsigned char>(m[i]);
  s &= 0xFF;
  const char* c = m.data() + m.size() - 4;
  return unsigned((c[0] - '0') * 100 + (c[1] - '0') * 10 + (c[2] - '0')) == s;
}

class FixMsg {
 public:
  static constexpr int kMaxFields = 64;

  bool parse(std::string_view m) noexcept {
    n_ = 0;
    raw_ = m;
    size_t i = 0;
    while (i < m.size()) {
      int tag = 0;
      while (i < m.size() && m[i] != '=') {
        if (m[i] < '0' || m[i] > '9') return false;
        tag = tag * 10 + (m[i] - '0');
        ++i;
      }
      if (i >= m.size()) return false;
      const size_t start = ++i;
      while (i < m.size() && m[i] != SOH) ++i;
      if (n_ < kMaxFields) f_[n_++] = {tag, m.substr(start, i - start)};
      ++i;
    }
    return true;
  }

  std::string_view get(int tag) const noexcept {
    for (int k = 0; k < n_; ++k)
      if (f_[k].tag == tag) return f_[k].val;
    return {};
  }
  bool has(int tag) const noexcept { return !get(tag).empty(); }
  std::string_view type() const noexcept { return get(35); }
  std::string_view raw() const noexcept { return raw_; }

  int64_t get_int(int tag, int64_t def = 0) const noexcept {
    std::string_view v = get(tag);
    if (v.empty()) return def;
    bool neg = v[0] == '-';
    int64_t x = 0;
    for (size_t i = neg ? 1 : 0; i < v.size(); ++i) {
      if (v[i] < '0' || v[i] > '9') break;
      x = x * 10 + (v[i] - '0');
    }
    return neg ? -x : x;
  }
  uint64_t get_uint(int tag) const noexcept { return uint64_t(get_int(tag)); }

  // Decimal string to fixed point (kPxScale). Extra decimals are truncated.
  int64_t get_price(int tag) const noexcept {
    std::string_view v = get(tag);
    int64_t whole = 0, frac = 0;
    int decimals = -1;
    for (char c : v) {
      if (c == '.') {
        decimals = 0;
        continue;
      }
      if (c < '0' || c > '9') break;
      if (decimals < 0)
        whole = whole * 10 + (c - '0');
      else if (decimals < 4) {
        frac = frac * 10 + (c - '0');
        ++decimals;
      }
    }
    for (int d = decimals < 0 ? 0 : decimals; d < 4; ++d) frac *= 10;
    return whole * kPxScale + frac;
  }

  char get_char(int tag) const noexcept {
    std::string_view v = get(tag);
    return v.empty() ? '\0' : v[0];
  }

 private:
  struct Field {
    int tag;
    std::string_view val;
  };
  Field f_[kMaxFields];
  int n_ = 0;
  std::string_view raw_;
};

}  // namespace og
