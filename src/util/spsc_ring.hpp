#pragma once
#include <atomic>
#include <cstddef>
#include <memory>

namespace kvx {

constexpr size_t ceil_pow2(size_t n) {
  size_t p = 2;
  while (p < n) p <<= 1;
  return p;
}

// Bounded single-producer / single-consumer ring. push() fails when full (the caller decides:
// kvx answers 503); nothing here blocks or allocates after construction. T must be trivially
// copyable. Producer-owned and consumer-owned fields sit on separate cache lines, each side
// caching the other's index so the shared line is touched only when the cache runs dry.
template <class T>
class SpscRing {
 public:
  explicit SpscRing(size_t capacity) : cap_(ceil_pow2(capacity)), mask_(cap_ - 1), buf_(new T[cap_]) {}
  size_t capacity() const { return cap_; }

  // Producer thread only. The tail store is seq_cst: it is one half of the Notifier handshake
  // (publish, then check "is the consumer asleep?").
  bool push(const T& v) {
    const size_t t = tail_.load(std::memory_order_relaxed);
    if (t - head_seen_ == cap_) {
      head_seen_ = head_.load(std::memory_order_acquire);
      if (t - head_seen_ == cap_) return false;
    }
    buf_[t & mask_] = v;
    tail_.store(t + 1, std::memory_order_seq_cst);
    return true;
  }

  // Consumer thread only.
  bool pop(T& out) {
    const size_t h = head_.load(std::memory_order_relaxed);
    if (h == tail_seen_) {
      tail_seen_ = tail_.load(std::memory_order_acquire);
      if (h == tail_seen_) return false;
    }
    out = buf_[h & mask_];
    head_.store(h + 1, std::memory_order_release);
    return true;
  }

  // Consumer thread only: the re-check after announcing sleep (other half of the handshake).
  bool empty_seq_cst() const { return head_.load(std::memory_order_relaxed) == tail_.load(std::memory_order_seq_cst); }

  // Any thread; monitoring only.
  size_t size_approx() const {
    const size_t t = tail_.load(std::memory_order_relaxed), h = head_.load(std::memory_order_relaxed);
    return t >= h ? t - h : 0;
  }

 private:
  const size_t cap_, mask_;
  std::unique_ptr<T[]> buf_;
  alignas(64) std::atomic<size_t> tail_{0};
  size_t head_seen_ = 0;  // producer's cached view of head_
  alignas(64) std::atomic<size_t> head_{0};
  size_t tail_seen_ = 0;  // consumer's cached view of tail_
};

}  // namespace kvx
