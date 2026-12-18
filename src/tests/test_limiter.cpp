#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <dojio/limiter.hpp>
#include <dojio/ring_engine.hpp>

namespace {

/// Creates an engine for the limiter tests.
std::unique_ptr<dojio::RingEngine> make_engine(std::uint32_t entries = 64) {
  auto result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = entries});
  REQUIRE(result.has_value());
  return std::move(result).value();
}

/// Polls the engine until the predicate holds or the timeout expires; returns whether
/// the predicate eventually held.
template <typename Predicate>
bool poll_until(dojio::RingEngine& engine, Predicate done, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    static_cast<void>(engine.poll(std::uint64_t{16}));
    if (!done()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  }
  return done();
}

/// Runs count non-blocking polls, sleeping between them, so a parked read can complete
/// (and possibly re-park) without any state change.
void pump(dojio::RingEngine& engine, std::int32_t count) {
  for (std::int32_t index = 0; index < count; ++index) {
    static_cast<void>(engine.poll(std::uint64_t{16}));
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
}

} // namespace

TEST_CASE("create_limiter bounds the counter to [min, max]") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 2);
  CHECK(limiter.value() == 0);

  std::int64_t calls = 0;
  auto increment = [&calls](dojio::RingEngine&) { calls += 1; };

  limiter.increment_and_do(*engine, increment);
  CHECK(calls == 1);
  CHECK(limiter.value() == 1);
  limiter.increment_and_do(*engine, increment);
  CHECK(calls == 2);
  CHECK(limiter.value() == 2);

  // the counter sits on max: the next increment parks and must not run yet
  limiter.increment_and_do(*engine, increment);
  CHECK(calls == 2);
  CHECK(limiter.value() == 2);
  static_cast<void>((*engine).poll(std::uint64_t{16}));
  CHECK(calls == 2);

  // a decrement runs inline, frees a slot and wakes the parked incrementer
  std::int64_t decrements = 0;
  limiter.decrement_and_do(*engine, [&decrements](dojio::RingEngine&) { decrements += 1; });
  CHECK(decrements == 1);
  CHECK(limiter.value() == 1);

  CHECK(poll_until(*engine, [&calls] { return calls == 3; }, std::chrono::milliseconds{200}));
  CHECK(limiter.value() == 2);
}

TEST_CASE("decrement_and_do parks at min and an increment wakes it") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 4);
  std::int64_t decrements = 0;
  std::int64_t increments = 0;

  // the counter starts at min: this decrement parks
  limiter.decrement_and_do(*engine, [&decrements](dojio::RingEngine&) { decrements += 1; });
  CHECK(decrements == 0);
  CHECK(limiter.value() == 0);
  static_cast<void>((*engine).poll(std::uint64_t{16}));
  CHECK(decrements == 0);

  // an increment runs inline and wakes the parked decrementer
  limiter.increment_and_do(*engine, [&increments](dojio::RingEngine&) { increments += 1; });
  CHECK(increments == 1);
  CHECK(limiter.value() == 1);

  CHECK(poll_until(*engine, [&decrements] { return decrements == 1; }, std::chrono::milliseconds{200}));
  CHECK(limiter.value() == 0);
}

TEST_CASE("parked incrementers are all woken when slots are freed") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 5);
  std::vector<std::uint64_t> woken;

  for (std::int64_t slot = 0; slot < 5; ++slot) {
    limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});
  }
  REQUIRE(limiter.value() == 5);

  for (std::uint64_t index = 0; index < 3; ++index) {
    limiter.increment_and_do(*engine, [&woken, index](dojio::RingEngine&) { woken.push_back(index); });
  }
  CHECK(woken.empty());
  CHECK(limiter.value() == 5);

  for (std::int64_t freed = 0; freed < 3; ++freed) {
    limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  }
  CHECK(limiter.value() == 2);

  CHECK(poll_until(*engine, [&woken] { return woken.size() == 3; }, std::chrono::milliseconds{500}));
  REQUIRE(woken.size() == 3);
  std::sort(woken.begin(), woken.end());
  CHECK(woken[0] == 0);
  CHECK(woken[1] == 1);
  CHECK(woken[2] == 2);
  // every woken incrementer re-acquired its slot
  CHECK(limiter.value() == 5);
}

TEST_CASE("create_limiter uses (0, 1024) by default") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter();
  CHECK(limiter.value() == 0);

  for (std::int64_t slot = 0; slot < 1024; ++slot) {
    limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});
  }
  CHECK(limiter.value() == 1024);

  bool ran = false;
  limiter.increment_and_do(*engine, [&ran](dojio::RingEngine&) { ran = true; });
  CHECK_FALSE(ran);
  CHECK(limiter.value() == 1024);

  // a decrement frees a slot and the parked incrementer must actually run
  limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  CHECK(limiter.value() == 1023);
  CHECK(poll_until(*engine, [&ran] { return ran; }, std::chrono::milliseconds{200}));
  CHECK(limiter.value() == 1024);
}

TEST_CASE("a copied limiter shares the counter") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 1);
  auto copy = limiter;

  copy.increment_and_do(*engine, [](dojio::RingEngine&) {});
  CHECK(limiter.value() == 1);
  CHECK(copy.value() == 1);
}

TEST_CASE("a limiter runs on a custom memory resource") {
  std::pmr::monotonic_buffer_resource resource;
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 1, &resource);

  std::int64_t increments = 0;
  auto increment = [&increments](dojio::RingEngine&) { increments += 1; };
  limiter.increment_and_do(*engine, increment);
  limiter.increment_and_do(*engine, increment);
  CHECK(increments == 1);
  CHECK(limiter.value() == 1);

  // the parked waiter state is allocated on the resource too: it must be woken and run
  limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  CHECK(limiter.value() == 0);
  CHECK(poll_until(*engine, [&increments] { return increments == 2; }, std::chrono::milliseconds{200}));
  CHECK(limiter.value() == 1);
}

TEST_CASE("a moved-from limiter is empty and safe to use") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 1);
  limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});

  auto moved = std::move(limiter);
  CHECK(moved.value() == 1);
  CHECK_FALSE(moved.closed());
  CHECK(limiter.value() == 0);
  CHECK(limiter.closed());

  // using the moved-from handle is a documented no-op, never a null dereference
  std::int64_t ran = 0;
  limiter.increment_and_do(*engine, [&ran](dojio::RingEngine&) { ran += 1; });
  limiter.decrement_and_do(*engine, [&ran](dojio::RingEngine&) { ran += 1; });
  CHECK(ran == 0);
  CHECK(limiter.value() == 0);
  CHECK(moved.value() == 1);
}

TEST_CASE("close drops parked waiters and refuses new work") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 1);
  CHECK_FALSE(limiter.closed());

  limiter.increment_and_do(*engine, [](dojio::RingEngine&) {}); // value 1 (max)
  std::int64_t parked = 0;
  limiter.increment_and_do(*engine, [&parked](dojio::RingEngine&) { parked += 1; });
  REQUIRE((*engine).count_operations(dojio::RingEngine::OperationState::Pending) == 1);

  limiter.close();
  CHECK(limiter.closed());
  CHECK(limiter.value() == 1);

  // the parked waiter is woken and dropped: its callback must not run
  pump(*engine, 4);
  CHECK((*engine).count_operations(dojio::RingEngine::OperationState::Pending) == 0);
  CHECK(parked == 0);

  // new operations are refused (no callback, no pending operation)
  std::int64_t late = 0;
  limiter.decrement_and_do(*engine, [&late](dojio::RingEngine&) { late += 1; });
  limiter.increment_and_do(*engine, [&late](dojio::RingEngine&) { late += 1; });
  CHECK(late == 0);
  CHECK(limiter.value() == 1);
  CHECK((*engine).count_operations(dojio::RingEngine::OperationState::Pending) == 0);

  // idempotent
  limiter.close();
  CHECK(limiter.closed());
}

TEST_CASE("close with no parked waiter is idempotent") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 2);
  limiter.close();
  limiter.close();
  CHECK(limiter.closed());
  CHECK(limiter.value() == 0);
  CHECK((*engine).count_operations(dojio::RingEngine::OperationState::Pending) == 0);
}

TEST_CASE("destroying the engine drops a parked waiter without dangling") {
  auto limiter = dojio::create_limiter(0, 1);
  std::int64_t ran = 0;
  {
    auto engine = make_engine();
    limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});                // value 1 (max)
    limiter.increment_and_do(*engine, [&ran](dojio::RingEngine&) { ran += 1; }); // parks on the read
    REQUIRE(limiter.value() == 1);
    // the engine is destroyed while the read is still pending: the waiter is dropped
  }
  CHECK(ran == 0);
  CHECK(limiter.value() == 1);

  // the limiter stays usable on another engine
  auto engine = make_engine();
  limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  CHECK(limiter.value() == 0);
}

TEST_CASE("a negative min lets the counter go below zero") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(-3, 2);
  CHECK(limiter.value() == -3);

  // the counter starts on the lower bound: this decrement parks
  std::int64_t released = 0;
  limiter.decrement_and_do(*engine, [&released](dojio::RingEngine&) { released += 1; });
  CHECK(released == 0);
  CHECK(limiter.value() == -3);

  // five increments reach max; the first one frees the parked decrementer
  for (std::int64_t step = 0; step < 5; ++step) {
    limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});
  }
  CHECK(limiter.value() == 2);
  CHECK(poll_until(*engine, [&released] { return released == 1; }, std::chrono::milliseconds{200}));
  CHECK(limiter.value() == 1);

  // decrements run down to the negative bound and then park
  std::int64_t parked = 0;
  for (std::int64_t step = 0; step < 4; ++step) {
    limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  }
  CHECK(limiter.value() == -3);
  limiter.decrement_and_do(*engine, [&parked](dojio::RingEngine&) { parked += 1; });
  CHECK(parked == 0);
  CHECK(limiter.value() == -3);
}

TEST_CASE("min == max builds a limiter that never moves") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(5, 5);
  CHECK(limiter.value() == 5);

  std::int64_t ran = 0;
  limiter.increment_and_do(*engine, [&ran](dojio::RingEngine&) { ran += 1; });
  limiter.decrement_and_do(*engine, [&ran](dojio::RingEngine&) { ran += 1; });
  CHECK(ran == 0);
  pump(*engine, 4);
  CHECK(ran == 0);
  CHECK(limiter.value() == 5);
}

TEST_CASE("create_limiter enforces its preconditions") {
  CHECK_THROWS_AS(dojio::create_limiter(10, 0), std::logic_error);
  CHECK_THROWS_AS(dojio::create_limiter(0, 1, nullptr), std::logic_error);
}

TEST_CASE("a continuation can drive the limiter again") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 1);
  std::vector<std::int64_t> order;
  constexpr std::int64_t total = 5;

  // acquire, do the work, then release and chain the next task; with max = 1 the whole
  // chain runs inline (each release frees the slot before the next acquire)
  auto step = [&](auto&& self, std::int64_t index) -> void {
    limiter.increment_and_do(*engine, [&, index](dojio::RingEngine& engine_ref) {
      order.push_back(index);
      limiter.decrement_and_do(engine_ref, [&, index](dojio::RingEngine&) {
        if (index + 1 < total) {
          self(self, index + 1);
        }
      });
    });
  };
  step(step, 0);

  REQUIRE(order.size() == static_cast<std::size_t>(total));
  for (std::int64_t index = 0; index < total; ++index) {
    CHECK(order[static_cast<std::size_t>(index)] == index);
  }
  CHECK(limiter.value() == 0);
}

TEST_CASE("a woken waiter that loses the race re-parks") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(-1, 1);
  CHECK(limiter.value() == -1);

  limiter.increment_and_do(*engine, [](dojio::RingEngine&) {}); // -1 -> 0
  limiter.increment_and_do(*engine, [](dojio::RingEngine&) {}); // 0 -> 1 (max)

  std::int64_t first = 0;
  std::int64_t second = 0;
  limiter.increment_and_do(*engine, [&first](dojio::RingEngine&) { first += 1; });
  limiter.increment_and_do(*engine, [&second](dojio::RingEngine&) { second += 1; });
  REQUIRE(limiter.value() == 1);

  // free one slot, then greedily take it back before the woken waiter runs
  limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});
  REQUIRE(limiter.value() == 1);

  // the woken waiter finds the counter back on max: it fails and re-parks, so no
  // callback may run
  pump(*engine, 8);
  CHECK(first == 0);
  CHECK(second == 0);
  CHECK(limiter.value() == 1);

  // two free slots wake both waiters (one of them re-armed) exactly once
  limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  CHECK(poll_until(*engine, [&first, &second] { return first == 1 && second == 1; }, std::chrono::milliseconds{500}));
  CHECK(limiter.value() == 1);
}

TEST_CASE("a move-only callback is supported") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 1);
  limiter.increment_and_do(*engine, [](dojio::RingEngine&) {}); // value 1 (max)

  auto token = std::make_unique<std::int64_t>(41);
  std::int64_t observed = 0;
  // the closure is move-only: it can only be stored by moving it into the waiter
  limiter.increment_and_do(*engine, [token = std::move(token), &observed](dojio::RingEngine&) { observed = *token; });
  limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});

  CHECK(poll_until(*engine, [&observed] { return observed == 41; }, std::chrono::milliseconds{200}));
}

TEST_CASE("many parked incrementers are claimed one per freed slot") {
  auto engine = make_engine(256);
  constexpr std::int64_t waiters = 64;
  auto limiter = dojio::create_limiter(-waiters, 1);
  CHECK(limiter.value() == -waiters);

  // reach max, then park every waiter
  for (std::int64_t step = 0; step < waiters + 1; ++step) {
    limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});
  }
  REQUIRE(limiter.value() == 1);

  std::int64_t done = 0;
  for (std::int64_t index = 0; index < waiters; ++index) {
    limiter.increment_and_do(*engine, [&done](dojio::RingEngine&) { done += 1; });
  }
  CHECK(done == 0);

  // free one slot per decrement; each must claim exactly one waiter
  for (std::int64_t index = 0; index < waiters; ++index) {
    limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  }
  CHECK(limiter.value() == 1 - waiters);

  CHECK(poll_until(*engine, [&done, waiters] { return done == waiters; }, std::chrono::milliseconds{2000}));
  CHECK(limiter.value() == 1);
}

TEST_CASE("many parked decrementers are claimed one per freed slot") {
  auto engine = make_engine(256);
  constexpr std::int64_t waiters = 64;
  auto limiter = dojio::create_limiter(0, waiters);
  CHECK(limiter.value() == 0);

  std::int64_t done = 0;
  for (std::int64_t index = 0; index < waiters; ++index) {
    limiter.decrement_and_do(*engine, [&done](dojio::RingEngine&) { done += 1; });
  }
  CHECK(done == 0);

  for (std::int64_t index = 0; index < waiters; ++index) {
    limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});
  }
  CHECK(limiter.value() == waiters);

  CHECK(poll_until(*engine, [&done, waiters] { return done == waiters; }, std::chrono::milliseconds{2000}));
  CHECK(limiter.value() == 0);
}

TEST_CASE("the counter never leaves [min, max] under a mixed workload") {
  auto engine = make_engine();
  auto limiter = dojio::create_limiter(0, 3);
  std::int64_t lowest = limiter.value();
  std::int64_t highest = limiter.value();

  auto touch = [&] {
    lowest = std::min(lowest, limiter.value());
    highest = std::max(highest, limiter.value());
    CHECK(limiter.value() >= 0);
    CHECK(limiter.value() <= 3);
  };

  for (std::int64_t step = 0; step < 64; ++step) {
    if (step % 4 == 3) {
      limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
    } else {
      limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});
    }
    touch();
    static_cast<void>((*engine).poll(std::uint64_t{16}));
    touch();
  }

  CHECK(lowest == 0);
  CHECK(highest <= 3);
}

TEST_CASE("incrementers and decrementers do not steal each other's wakeups") {
  auto engine = make_engine(256);
  auto limiter = dojio::create_limiter(0, 1);

  // Fill to max (1), then park an incrementer
  limiter.increment_and_do(*engine, [](dojio::RingEngine&) {});
  REQUIRE(limiter.value() == 1);

  std::int32_t inc_woken = 0;
  std::int32_t dec_woken = 0;
  limiter.increment_and_do(*engine, [&inc_woken](dojio::RingEngine&) { inc_woken += 1; });
  limiter.increment_and_do(*engine, [&inc_woken](dojio::RingEngine&) { inc_woken += 1; });

  // Drop to 0 (wakes one incrementer via increment_event), then park a decrementer (on decrement_event)
  limiter.decrement_and_do(*engine, [](dojio::RingEngine&) {});
  REQUIRE(limiter.value() == 0);
  limiter.decrement_and_do(*engine, [&dec_woken](dojio::RingEngine&) { dec_woken += 1; });

  // The incrementer must wake and run (taking counter back to 1), which wakes the decrementer (taking it to 0),
  // which wakes the second incrementer (taking it to 1)!
  CHECK(poll_until(*engine, [&] { return inc_woken == 2 && dec_woken == 1; }, std::chrono::milliseconds{1000}));
  CHECK(limiter.value() == 1);
}
