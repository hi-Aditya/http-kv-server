#pragma once
#include <sys/eventfd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>

#include "util/fd.hpp"

namespace kvx {

// Wake-up for one consumer thread that blocks in poll/epoll on fd(). Sleep protocol (Dekker):
//   consumer: announce_sleep(); re-check every queue with SpscRing::empty_seq_cst();
//             if all empty, block on fd(); then cancel_sleep() and drain().
//   producer: push() (seq_cst tail store); notify().
// All four of {announce store, queue re-check, tail store, flag load} are seq_cst, so in the
// single total order either the consumer's re-check sees the new item, or the producer sees
// the flag and writes the eventfd. A write after the consumer already moved on only causes one
// spurious wake-up. Any thread may call notify().
class Notifier {
 public:
  Notifier() : fd_(own(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), "eventfd")) {}
  int fd() const { return fd_.get(); }

  void announce_sleep() { sleeping_.store(true, std::memory_order_seq_cst); }
  void cancel_sleep() { sleeping_.store(false, std::memory_order_relaxed); }
  void drain() {  // EAGAIN just means nothing was pending
    uint64_t v;
    ssize_t r = ::read(fd_.get(), &v, sizeof v);
    (void)r;
  }

  void notify() {
    if (!sleeping_.load(std::memory_order_seq_cst)) return;
    const uint64_t one = 1;
    ssize_t r;
    do r = ::write(fd_.get(), &one, sizeof one); while (r < 0 && errno == EINTR);
    // EAGAIN (counter saturated) still means "already signalled".
  }

 private:
  Fd fd_;
  std::atomic<bool> sleeping_{false};
};

}  // namespace kvx
