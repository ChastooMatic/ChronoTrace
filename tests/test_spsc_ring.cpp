// SpscRing: ordering, wrap-around, lapped consumers and torn-read freedom.

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "chronotrace/spsc_ring.hpp"

using namespace chronotrace;

namespace {

// 32-byte payload whose words are all derived from `a`. A torn read (words from
// two different pushes) is detected by consistent() with overwhelming probability.
struct Payload {
  std::uint64_t a;
  std::uint64_t b;
  std::uint64_t c;
  std::uint64_t d;
};

[[nodiscard]] Payload make_payload(std::uint64_t i) noexcept {
  return Payload{i, ~i, i * 3 + 1, i ^ 0x9E3779B97F4A7C15ULL};
}

[[nodiscard]] bool consistent(const Payload& p) noexcept {
  const Payload m = make_payload(p.a);
  return p.b == m.b && p.c == m.c && p.d == m.d;
}

}  // namespace

TEST_CASE("empty ring reports nothing readable", "[spsc]") {
  SpscRing<Payload, 8> ring;
  Payload out{};
  CHECK(ring.head() == 0);
  CHECK(ring.oldest() == 0);
  CHECK(ring.size() == 0);
  CHECK_FALSE(ring.latest(out));
  CHECK(ring.try_read(0, out) == ReadStatus::NotYet);
  CHECK(decltype(ring)::capacity() == 8);
  CHECK(decltype(ring)::memory_bytes() == 8 * (sizeof(Payload) + sizeof(std::uint64_t)));

  auto cursor = ring.cursor_at_head();
  CHECK_FALSE(ring.poll(cursor, out));
  CHECK(cursor.dropped == 0);
}

TEST_CASE("push assigns consecutive sequence numbers and values read back intact", "[spsc]") {
  SpscRing<Payload, 8> ring;
  for (std::uint64_t i = 0; i < 5; ++i) CHECK(ring.push(make_payload(i)) == i);

  CHECK(ring.head() == 5);
  CHECK(ring.size() == 5);
  CHECK(ring.oldest() == 0);

  Payload out{};
  for (std::uint64_t i = 0; i < 5; ++i) {
    REQUIRE(ring.try_read(i, out) == ReadStatus::Ok);
    CHECK(out.a == i);
    CHECK(consistent(out));
  }
  CHECK(ring.try_read(5, out) == ReadStatus::NotYet);
  REQUIRE(ring.latest(out));
  CHECK(out.a == 4);
}

TEST_CASE("a full ring keeps everything; the next push evicts exactly the oldest", "[spsc]") {
  SpscRing<Payload, 8> ring;
  for (std::uint64_t i = 0; i < 8; ++i) ring.push(make_payload(i));
  CHECK(ring.size() == 8);
  CHECK(ring.oldest() == 0);

  Payload out{};
  for (std::uint64_t i = 0; i < 8; ++i) CHECK(ring.try_read(i, out) == ReadStatus::Ok);

  ring.push(make_payload(8));
  CHECK(ring.size() == 8);
  CHECK(ring.oldest() == 1);
  CHECK(ring.try_read(0, out) == ReadStatus::Overwritten);
  REQUIRE(ring.try_read(1, out) == ReadStatus::Ok);
  CHECK(out.a == 1);
  REQUIRE(ring.try_read(8, out) == ReadStatus::Ok);
  CHECK(out.a == 8);
}

TEST_CASE("wrap-around: old sequences report Overwritten, survivors read correctly", "[spsc]") {
  SpscRing<Payload, 8> ring;
  for (std::uint64_t i = 0; i < 20; ++i) ring.push(make_payload(i));

  CHECK(ring.head() == 20);
  CHECK(ring.oldest() == 12);
  CHECK(ring.size() == 8);

  Payload out{};
  for (std::uint64_t i = 0; i < 12; ++i) CHECK(ring.try_read(i, out) == ReadStatus::Overwritten);
  for (std::uint64_t i = 12; i < 20; ++i) {
    REQUIRE(ring.try_read(i, out) == ReadStatus::Ok);
    CHECK(out.a == i);
    CHECK(consistent(out));
  }
  REQUIRE(ring.latest(out));
  CHECK(out.a == 19);
}

TEST_CASE("read_range clamps to the oldest survivor and stops at the head", "[spsc]") {
  SpscRing<Payload, 8> ring;
  for (std::uint64_t i = 0; i < 20; ++i) ring.push(make_payload(i));

  SECTION("starting before the oldest element") {
    std::vector<Payload> out;
    const auto info = ring.read_range(0, 100, out);
    CHECK(info.first_sequence == 12);
    CHECK(info.count == 8);
    REQUIRE(out.size() == 8);
    for (std::size_t i = 0; i < out.size(); ++i) CHECK(out[i].a == 12 + i);
  }
  SECTION("max_count limits the run") {
    std::vector<Payload> out;
    const auto info = ring.read_range(15, 2, out);
    CHECK(info.first_sequence == 15);
    CHECK(info.count == 2);
    REQUIRE(out.size() == 2);
    CHECK(out[0].a == 15);
    CHECK(out[1].a == 16);
  }
  SECTION("running into the head") {
    std::vector<Payload> out;
    const auto info = ring.read_range(18, 10, out);
    CHECK(info.first_sequence == 18);
    CHECK(info.count == 2);
  }
  SECTION("starting at or past the head yields nothing") {
    std::vector<Payload> out;
    CHECK(ring.read_range(20, 10, out).count == 0);
    CHECK(ring.read_range(500, 10, out).count == 0);
    CHECK(out.empty());
  }
  SECTION("results are appended to existing content") {
    std::vector<Payload> out{make_payload(999)};
    const auto info = ring.read_range(17, 3, out);
    CHECK(info.count == 3);
    REQUIRE(out.size() == 4);
    CHECK(out[0].a == 999);
    CHECK(out[1].a == 17);
  }
}

TEST_CASE("cursors stream in order and report caught-up", "[spsc]") {
  SpscRing<Payload, 8> ring;
  auto head_cursor = ring.cursor_at_head();
  Payload out{};
  CHECK_FALSE(ring.poll(head_cursor, out));

  for (std::uint64_t i = 0; i < 3; ++i) ring.push(make_payload(i));
  for (std::uint64_t i = 0; i < 3; ++i) {
    REQUIRE(ring.poll(head_cursor, out));
    CHECK(out.a == i);
  }
  CHECK_FALSE(ring.poll(head_cursor, out));
  CHECK(head_cursor.dropped == 0);
}

TEST_CASE("a cursor at the oldest element replays the surviving history without drops", "[spsc]") {
  SpscRing<Payload, 8> ring;
  for (std::uint64_t i = 0; i < 20; ++i) ring.push(make_payload(i));

  auto cursor = ring.cursor_at_oldest();
  CHECK(cursor.next == 12);
  Payload out{};
  std::uint64_t expect = 12;
  while (ring.poll(cursor, out)) CHECK(out.a == expect++);
  CHECK(expect == 20);
  CHECK(cursor.dropped == 0);
}

TEST_CASE("a lapped consumer skips forward past a guard band and counts the drops", "[spsc]") {
  SpscRing<Payload, 64> ring;  // lap guard = 64 / 16 = 4
  for (std::uint64_t i = 0; i < 200; ++i) ring.push(make_payload(i));

  typename SpscRing<Payload, 64>::Cursor cursor{};  // starts at sequence 0, long gone
  Payload out{};
  REQUIRE(ring.poll(cursor, out));
  CHECK(out.a == 136 + 4);  // oldest (136) + guard
  CHECK(cursor.dropped == 140);

  std::uint64_t delivered = 1;
  std::uint64_t prev = out.a;
  while (ring.poll(cursor, out)) {
    CHECK(out.a == prev + 1);
    prev = out.a;
    ++delivered;
  }
  CHECK(prev == 199);
  CHECK(delivered == 60);
  CHECK(cursor.dropped + delivered == 200);
}

TEST_CASE("a lapped consumer of a two-slot ring still makes progress", "[spsc]") {
  SpscRing<Payload, 2> ring;
  for (std::uint64_t i = 0; i < 10; ++i) ring.push(make_payload(i));

  typename SpscRing<Payload, 2>::Cursor cursor{};
  Payload out{};
  REQUIRE(ring.poll(cursor, out));
  CHECK(out.a == 9);
  CHECK(cursor.dropped == 9);
  CHECK_FALSE(ring.poll(cursor, out));
}

TEST_CASE("concurrent readers never observe a torn element", "[spsc][stress]") {
  constexpr std::uint64_t kTotal = 300'000;
  SpscRing<Payload, 256> ring;  // tiny ring => constant overwriting under the readers

  std::atomic<bool> done{false};
  std::atomic<bool> bad{false};

  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kTotal; ++i) {
      ring.push(make_payload(i));
      if ((i & 1023) == 1023) std::this_thread::yield();
    }
    done.store(true, std::memory_order_release);
  });

  std::uint64_t delivered = 0;
  typename SpscRing<Payload, 256>::Cursor cursor{};
  std::thread streamer([&] {
    Payload p{};
    std::uint64_t last = 0;
    bool have_last = false;
    for (;;) {
      const bool finished = done.load(std::memory_order_acquire);
      if (ring.poll(cursor, p)) {
        if (!consistent(p) || p.a != cursor.next - 1 || (have_last && p.a <= last)) bad.store(true);
        last = p.a;
        have_last = true;
        ++delivered;
        continue;
      }
      if (finished) break;
      std::this_thread::yield();
    }
  });

  std::atomic<std::uint64_t> sampled{0};
  auto sampler = [&](std::uint64_t seed) {
    std::uint64_t rng = seed;
    Payload p{};
    while (!done.load(std::memory_order_acquire)) {
      const std::uint64_t h = ring.head();
      if (h == 0) {
        std::this_thread::yield();
        continue;
      }
      rng ^= rng << 13;
      rng ^= rng >> 7;
      rng ^= rng << 17;
      const std::uint64_t oldest = ring.oldest();
      const std::uint64_t seq = oldest + rng % (h - oldest);
      if (ring.try_read(seq, p) == ReadStatus::Ok) {
        if (!consistent(p) || p.a != seq) bad.store(true);
        sampled.fetch_add(1, std::memory_order_relaxed);
      }
      if (ring.latest(p) && !consistent(p)) bad.store(true);
    }
  };
  std::thread sampler_a(sampler, 0x1234567ULL);
  std::thread sampler_b(sampler, 0x89ABCDEFULL);

  producer.join();
  streamer.join();
  sampler_a.join();
  sampler_b.join();

  CHECK_FALSE(bad.load());
  // Every sequence number is either delivered or accounted for as dropped.
  CHECK(cursor.next == kTotal);
  CHECK(delivered + cursor.dropped == kTotal);
  CHECK(delivered > 0);
}
