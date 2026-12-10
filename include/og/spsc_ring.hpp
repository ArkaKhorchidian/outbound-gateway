#pragma once
// Single-producer single-consumer ring used to hand signals from the strategy
// thread to the gateway thread without locks. Head and tail live on separate
// cache lines, and each side caches the other's index to avoid reading the
// shared atomic on every call.
#include <atomic>
#include <cstddef>
#include <type_traits>

namespace og {

inline constexpr size_t kCacheLine = 64;

template <typename T, size_t N>
class SpscRing {
  static_assert(N > 0 && (N & (N - 1)) == 0, "capacity must be a power of two");
  static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable");

 public:
  bool try_push(const T& v) noexcept {
    const size_t h = head_.load(std::memory_order_relaxed);
    if (h - tail_cache_ == N) {
      tail_cache_ = tail_.load(std::memory_order_acquire);
      if (h - tail_cache_ == N) return false;  // full
    }
    buf_[h & (N - 1)] = v;
    head_.store(h + 1, std::memory_order_release);
    return true;
  }

  bool try_pop(T& out) noexcept {
    const size_t t = tail_.load(std::memory_order_relaxed);
    if (t == head_cache_) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (t == head_cache_) return false;  // empty
    }
    out = buf_[t & (N - 1)];
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }

 private:
  alignas(kCacheLine) std::atomic<size_t> head_{0};
  alignas(kCacheLine) size_t tail_cache_ = 0;  // producer-owned
  alignas(kCacheLine) std::atomic<size_t> tail_{0};
  alignas(kCacheLine) size_t head_cache_ = 0;  // consumer-owned
  alignas(kCacheLine) T buf_[N];
};

}  // namespace og
