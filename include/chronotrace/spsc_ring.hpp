// ChronoTrace - lock-free single-producer ring buffer.
//
// Design
// ------
// * Exactly one producer thread calls push(). push() is wait-free: it never
//   blocks, never allocates and never fails. When the ring is full the oldest
//   element is overwritten, which is exactly what a rolling 5-minute history
//   wants.
// * Any number of reader threads may read concurrently (live Cursor streaming,
//   history backfill, exports) without ever blocking the producer.
// * Every slot is protected by a sequence lock ("seqlock") whose stamp encodes
//   the absolute sequence number of the element it holds:
//       stamp == 2*seq + 1  -> slot is being written (odd)
//       stamp == 2*seq + 2  -> slot holds element `seq` (even)
//   A reader that observes a stamp for a *newer* sequence knows its element was
//   overwritten (ReadStatus::Overwritten) - it can never observe a torn value.
// * Slot payloads are stored as arrays of relaxed std::atomic<uint64_t> words
//   so the seqlock is free of data races under the C++ memory model (and
//   therefore clean under sanitizers), at zero cost on x86-64 and AArch64.
// * All hot atomics live on their own 64-byte cache lines (alignas(64)).
//
// Memory: Capacity * sizeof(T) payload bytes + 8 bytes of stamp per slot.
// For 30,000 telemetry frames of 192 bytes that is ~6.0 MB.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <vector>

namespace chronotrace {

inline constexpr std::size_t kCacheLine = 64;

enum class ReadStatus : std::uint8_t {
  Ok,          // `out` holds the requested element
  NotYet,      // the element has not been produced yet
  Overwritten  // the element was produced but has since been overwritten
};

namespace detail {

template <typename U>
struct AlignedDeleter {
  void operator()(U* p) const noexcept {
    ::operator delete(static_cast<void*>(p), std::align_val_t{kCacheLine});
  }
};

template <typename U>
using AlignedArray = std::unique_ptr<U[], AlignedDeleter<U>>;

template <typename U>
[[nodiscard]] AlignedArray<U> make_aligned_array(std::size_t count) {
  static_assert(std::is_trivially_destructible_v<U>);
  void* raw = ::operator new(count * sizeof(U), std::align_val_t{kCacheLine});
  U* p = static_cast<U*>(raw);
  std::uninitialized_value_construct_n(p, count);
  return AlignedArray<U>(p);
}

}  // namespace detail

template <typename T, std::size_t Capacity>
class SpscRing {
  static_assert(Capacity >= 2, "ring needs at least two slots");
  static_assert(std::is_trivially_copyable_v<T>, "ring elements must be trivially copyable");
  static_assert(sizeof(T) % sizeof(std::uint64_t) == 0, "element size must be a multiple of 8 bytes");
  static_assert(alignof(T) <= alignof(std::uint64_t), "element alignment must not exceed 8 bytes");

  static constexpr std::size_t kWordsPerSlot = sizeof(T) / sizeof(std::uint64_t);
  // After a reader is lapped it resumes this many elements past the oldest
  // surviving one so that it is not immediately lapped again.
  static constexpr std::uint64_t kLapGuard = (Capacity / 16 > 0) ? Capacity / 16 : 1;

 public:
  using value_type = T;

  // Consumer position for streaming reads. `dropped` counts elements the
  // consumer missed because it was lapped by the producer.
  struct Cursor {
    std::uint64_t next = 0;
    std::uint64_t dropped = 0;
  };

  struct RangeInfo {
    std::uint64_t first_sequence = 0;
    std::size_t count = 0;
  };

  SpscRing()
      : stamps_(detail::make_aligned_array<std::atomic<std::uint64_t>>(Capacity)),
        words_(detail::make_aligned_array<std::atomic<std::uint64_t>>(Capacity * kWordsPerSlot)) {}

  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;

  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }
  [[nodiscard]] static constexpr std::size_t memory_bytes() noexcept {
    return Capacity * (sizeof(T) + sizeof(std::uint64_t));
  }

  // ---- producer side (single thread only) --------------------------------

  // Wait-free. Returns the absolute sequence number assigned to `value`.
  std::uint64_t push(const T& value) noexcept {
    const std::uint64_t seq = head_.load(std::memory_order_relaxed);
    const std::size_t slot = static_cast<std::size_t>(seq % Capacity);

    std::uint64_t buf[kWordsPerSlot];
    std::memcpy(buf, &value, sizeof(T));

    std::atomic<std::uint64_t>& stamp = stamps_[slot];
    std::atomic<std::uint64_t>* dst = words_.get() + slot * kWordsPerSlot;

    stamp.store(2 * seq + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    for (std::size_t i = 0; i < kWordsPerSlot; ++i) {
      dst[i].store(buf[i], std::memory_order_relaxed);
    }
    stamp.store(2 * seq + 2, std::memory_order_release);
    head_.store(seq + 1, std::memory_order_release);
    return seq;
  }

  // ---- reader side (any thread) -------------------------------------------

  // Sequence number the next push() will receive == number of elements ever pushed.
  [[nodiscard]] std::uint64_t head() const noexcept { return head_.load(std::memory_order_acquire); }

  // Oldest sequence number that may still be readable.
  [[nodiscard]] std::uint64_t oldest() const noexcept {
    const std::uint64_t h = head();
    return h > Capacity ? h - Capacity : 0;
  }

  [[nodiscard]] std::size_t size() const noexcept {
    const std::uint64_t h = head();
    return h < Capacity ? static_cast<std::size_t>(h) : Capacity;
  }

  [[nodiscard]] ReadStatus try_read(std::uint64_t seq, T& out) const noexcept {
    if (seq >= head_.load(std::memory_order_acquire)) return ReadStatus::NotYet;

    const std::size_t slot = static_cast<std::size_t>(seq % Capacity);
    const std::uint64_t expected = 2 * seq + 2;

    const std::uint64_t s1 = stamps_[slot].load(std::memory_order_acquire);
    if (s1 != expected) return s1 > expected ? ReadStatus::Overwritten : ReadStatus::NotYet;

    std::uint64_t buf[kWordsPerSlot];
    const std::atomic<std::uint64_t>* src = words_.get() + slot * kWordsPerSlot;
    for (std::size_t i = 0; i < kWordsPerSlot; ++i) {
      buf[i] = src[i].load(std::memory_order_relaxed);
    }
    std::atomic_thread_fence(std::memory_order_acquire);

    if (stamps_[slot].load(std::memory_order_relaxed) != expected) return ReadStatus::Overwritten;
    std::memcpy(&out, buf, sizeof(T));
    return ReadStatus::Ok;
  }

  // Newest element, if any.
  [[nodiscard]] bool latest(T& out) const noexcept {
    for (int attempt = 0; attempt < 4; ++attempt) {
      const std::uint64_t h = head();
      if (h == 0) return false;
      if (try_read(h - 1, out) == ReadStatus::Ok) return true;
    }
    return false;
  }

  [[nodiscard]] Cursor cursor_at_head() const noexcept { return Cursor{head(), 0}; }
  [[nodiscard]] Cursor cursor_at_oldest() const noexcept { return Cursor{oldest(), 0}; }

  // Streaming read. Returns true and advances the cursor when an element was
  // delivered, false when the consumer has caught up with the producer. If the
  // consumer was lapped it skips forward and accounts for it in cursor.dropped.
  [[nodiscard]] bool poll(Cursor& cursor, T& out) const noexcept {
    for (;;) {
      switch (try_read(cursor.next, out)) {
        case ReadStatus::Ok:
          ++cursor.next;
          return true;
        case ReadStatus::NotYet:
          return false;
        case ReadStatus::Overwritten: {
          const std::uint64_t h = head();
          const std::uint64_t target = std::min(h, std::max(cursor.next + 1, oldest() + kLapGuard));
          cursor.dropped += target - cursor.next;
          cursor.next = target;
          break;
        }
      }
    }
  }

  // Appends up to `max_count` contiguous elements starting at `first` (clamped
  // to the oldest surviving element) to `out`. Stops early at the producer's
  // head or if the range is overwritten while being copied, so the returned
  // run is always contiguous.
  RangeInfo read_range(std::uint64_t first, std::size_t max_count, std::vector<T>& out) const {
    RangeInfo info;
    std::uint64_t seq = std::max(first, oldest());
    info.first_sequence = seq;
    T tmp{};
    bool started = false;
    while (info.count < max_count) {
      const ReadStatus st = try_read(seq, tmp);
      if (st == ReadStatus::NotYet) break;
      if (st == ReadStatus::Overwritten) {
        if (started) break;
        seq = std::max(seq + 1, oldest());
        info.first_sequence = seq;
        continue;
      }
      if (!started) {
        info.first_sequence = seq;
        started = true;
      }
      out.push_back(tmp);
      ++info.count;
      ++seq;
    }
    return info;
  }

 private:
  alignas(kCacheLine) std::atomic<std::uint64_t> head_{0};
  alignas(kCacheLine) detail::AlignedArray<std::atomic<std::uint64_t>> stamps_;
  detail::AlignedArray<std::atomic<std::uint64_t>> words_;
};

}  // namespace chronotrace
