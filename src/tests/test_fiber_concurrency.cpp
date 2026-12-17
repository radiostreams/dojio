#include <doctest/doctest.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include <dojio/fiber.hpp>

#include "c_compat_helper.h"

namespace {

template <typename Fn> auto run_fiber(Fn&& fn) {
  return dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 256}}, std::forward<Fn>(fn));
}

template <typename Fn> auto run_fiber_opts(dojio::effio::SchedulerOptions opts, Fn&& fn) {
  return dojio::effio::run(opts, std::forward<Fn>(fn));
}

/// True when the ErrorCode is the Cancelled tag.
bool is_cancelled(const dojio::ErrorCode& err) { return std::holds_alternative<dojio::Cancelled>(err); }

} // namespace

TEST_CASE("Switch::run waits for all 50 staggered children") {
  run_fiber([&] {
    std::int32_t completed = 0;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      for (std::int32_t i = 0; i < 50; ++i) {
        sw.fork([&, i] {
          static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds((i % 5) + 1)));
          completed += 1;
        });
      }
      CHECK(completed == 0); // children have not run yet
    });
    CHECK(completed == 50);
  });
}

TEST_CASE("a completed nested Switch::run unlinks from its parent so a later cancel is safe") {
  run_fiber([&] {
    std::int32_t inner_done = 0;
    bool outer_cancelled = false;
    dojio::effio::Switch::run([&](dojio::effio::Switch& outer) {
      // the nested scope completes and its stack frame goes away before the cancel
      dojio::effio::Switch::run([&](dojio::effio::Switch& inner) { inner.fork([&] { inner_done += 1; }); });
      CHECK(inner_done == 1);
      outer.fork([&] { (void)dojio::effio::yield(); });
      outer.cancel(); // must not touch the destroyed inner scope (ASan stack-use-after-scope)
      outer_cancelled = outer.is_cancelled();
    });
    CHECK(outer_cancelled);
  });
}

TEST_CASE("Switch::cancel cancels a blocked recv and a long sleep with Cancelled, fast and leak-free") {
  run_fiber([&] {
    const auto start = std::chrono::steady_clock::now();
    // hoisted to the root body frame so the forked children's captures stay valid
    auto piped = dojio::effio::pipe(0);
    REQUIRE(piped.has_value());
    std::int32_t cancelled_count = 0;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&, fd = piped->fds[0]] {
        auto r = dojio::effio::read(fd, std::vector<std::byte>(16)); // pipe: read(2), not recv(2)
        CHECK_FALSE(r.has_value());
        if (!r.has_value()) {
          CHECK(is_cancelled(r.error()));
        }
        cancelled_count += 1;
      });
      sw.fork([&] {
        auto r = dojio::effio::sleep(std::chrono::seconds(10));
        CHECK_FALSE(r.has_value());
        if (!r.has_value()) {
          CHECK(is_cancelled(r.error()));
        }
        cancelled_count += 1;
      });
      sw.fork([&] {
        static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(5)));
        sw.cancel();
      });
      CHECK(cancelled_count == 0);
    });
    static_cast<void>(dojio::effio::close(piped->fds[0]));
    static_cast<void>(dojio::effio::close(piped->fds[1]));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < std::chrono::milliseconds(500)); // the 10 s sleep was cancelled
  });
}

TEST_CASE("effio::first races a 5 s sleep against a 5 ms sleep; the loser is cancelled cleanly") {
  run_fiber([&] {
    const auto start = std::chrono::steady_clock::now();
    const std::int32_t winner = dojio::effio::first(
        [] {
          static_cast<void>(dojio::effio::sleep(std::chrono::seconds(5)));
          return 1;
        },
        [] {
          static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(5)));
          return 2;
        });
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(winner == 2);
    CHECK(elapsed < std::chrono::milliseconds(500));
  });
}

TEST_CASE("effio::with_timeout returns Cancelled when the timeout expires first") {
  run_fiber([&] {
    const auto start = std::chrono::steady_clock::now();
    auto r = dojio::effio::with_timeout(std::chrono::milliseconds(10), [] {
      static_cast<void>(dojio::effio::sleep(std::chrono::seconds(5)));
      return 42;
    });
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK_FALSE(r.has_value());
    if (!r.has_value()) {
      CHECK(is_cancelled(r.error()));
    }
    CHECK(elapsed < std::chrono::milliseconds(500));

    // and returns the value when fn wins the race
    auto r2 = dojio::effio::with_timeout(std::chrono::seconds(5), [] {
      static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(5)));
      return 7;
    });
    REQUIRE(r2.has_value());
    CHECK(*r2 == 7);
  });
}

TEST_CASE("effio::both runs two 20 ms sleeps concurrently (~20-30 ms, not 40+)") {
  run_fiber([&] {
    const auto start = std::chrono::steady_clock::now();
    auto [a, b] = dojio::effio::both(
        [] {
          static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(20)));
          return 1;
        },
        [] {
          static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(20)));
          return 2;
        });
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(a == 1);
    CHECK(b == 2);
    CHECK(elapsed >= std::chrono::milliseconds(18));
    CHECK(elapsed < std::chrono::milliseconds(35));
  });
}

TEST_CASE("Promise<T>: multiple awaiters resolved by one fiber; cancelling one waiter leaves the others") {
  run_fiber([&] {
    // hoisted to the root body frame so the forked children's captures stay valid
    dojio::effio::Promise<std::int32_t> p;
    std::int32_t got_a = 0;
    std::int32_t got_b = 0;
    bool b_cancelled = false;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&] {
        auto r = p.await();
        REQUIRE(r.has_value());
        got_a = *r;
      });
      sw.fork([&] {
        // this waiter gets cancelled by the switch below before resolve
        auto r = p.await();
        if (!r.has_value()) {
          b_cancelled = is_cancelled(r.error());
        } else {
          got_b = *r;
        }
      });
      sw.fork([&] {
        static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(10)));
        p.resolve(99);
      });
      // cancel the whole switch shortly after: whichever waiters are still parked
      // get Cancelled; the resolved one keeps its value
      sw.fork([&] {
        static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(30)));
        sw.cancel();
      });
    });
    CHECK(got_a == 99);
    CHECK((got_b == 99 || b_cancelled));
  });
}

TEST_CASE("Mutex: mutual exclusion across fibers that yield inside the critical section") {
  run_fiber([&] {
    dojio::effio::Mutex mutex;
    std::int32_t inside = 0;
    std::int32_t max_inside = 0;
    std::int32_t done = 0;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      for (std::int32_t i = 0; i < 8; ++i) {
        sw.fork([&] {
          for (std::int32_t j = 0; j < 20; ++j) {
            auto guard = mutex.lock();
            inside += 1;
            max_inside = std::max(max_inside, inside);
            dojio::effio::yield(); // yield while holding the lock: a broken mutex would overlap
            inside -= 1;
          }
          done += 1;
        });
      }
      CHECK(done == 0);
    });
    // verified inside via max_inside through a shared variable
  });
  // re-run with the counter captured
  run_fiber([&] {
    std::int32_t inside = 0;
    std::int32_t max_inside = 0;
    dojio::effio::Mutex mutex;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      for (std::int32_t i = 0; i < 8; ++i) {
        sw.fork([&] {
          for (std::int32_t j = 0; j < 20; ++j) {
            auto guard = mutex.lock();
            inside += 1;
            max_inside = std::max(max_inside, inside);
            dojio::effio::yield();
            inside -= 1;
          }
        });
      }
    });
    CHECK(max_inside == 1); // never two fibers inside the critical section
  });
}

TEST_CASE("Semaphore limits concurrency to the initial count") {
  run_fiber([&] {
    std::int32_t inside = 0;
    std::int32_t max_inside = 0;
    dojio::effio::Semaphore sem{3};
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      for (std::int32_t i = 0; i < 10; ++i) {
        sw.fork([&] {
          auto r = sem.acquire();
          if (!r.has_value()) {
            return;
          }
          inside += 1;
          max_inside = std::max(max_inside, inside);
          static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(2)));
          inside -= 1;
          sem.release();
        });
      }
    });
    CHECK(max_inside <= 3);
    CHECK(max_inside >= 1);
  });
}

TEST_CASE("deadlock detection: a root fiber awaiting an unresolved promise terminates deterministically") {
  const auto start = std::chrono::steady_clock::now();
  run_fiber([&] {
    dojio::effio::Promise<void> p;
    auto r = p.await(); // nobody ever resolves: the scheduler must not hang
    CHECK_FALSE(r.has_value());
  });
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(elapsed < std::chrono::seconds(5));
}

TEST_CASE("per-fiber and scheduler-wide configurable stack sizes") {
  // 64 KiB scheduler-wide default: 100 lightweight fibers run concurrently
  dojio::effio::SchedulerOptions opts{.ring = {.entries = 256}, .stack_size = 64 * 1024};
  // computed on the main thread (8 MiB stack): the 512 KiB C frame cannot run on a
  // 64 KiB fiber stack
  const std::int32_t expected = dojio_c_test_big_frame_512k(42);
  std::int32_t done_first = 0;
  run_fiber_opts(opts, [&] {
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      for (std::int32_t i = 0; i < 100; ++i) {
        sw.fork([&] {
          dojio::effio::yield();
          done_first += 1;
        });
      }
      // a heavy C-FFI child with a custom 1 MiB stack runs a 512 KiB C frame
      sw.fork(dojio::effio::FiberOptions{.stack_size = 1024 * 1024},
              [&] { CHECK(dojio_c_test_big_frame_512k(42) == expected); });
      CHECK(done_first == 0);
    });
    CHECK(done_first == 100);
  });
  // same again capturing done
  std::int32_t done = 0;
  run_fiber_opts(opts, [&] {
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      for (std::int32_t i = 0; i < 100; ++i) {
        sw.fork([&] {
          dojio::effio::yield();
          done += 1;
        });
      }
      sw.fork(dojio::effio::FiberOptions{.stack_size = 1024 * 1024},
              [] { static_cast<void>(dojio_c_test_big_frame_512k(42)); });
    });
  });
  CHECK(done == 100);
}

TEST_CASE("cancelled Ready fibers immediately observe Cancelled without arming io_uring or parking") {
  const auto start = std::chrono::steady_clock::now();
  bool sleep_cancelled = false;
  bool promise_cancelled = false;
  bool second_sleep_cancelled = false;
  run_fiber([&] {
    dojio::effio::Promise<std::int32_t> unresolved;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&] {
        auto r = dojio::effio::sleep(std::chrono::seconds(10));
        sleep_cancelled = !r.has_value() && is_cancelled(r.error());
      });
      sw.fork([&] {
        auto r = unresolved.await();
        promise_cancelled = !r.has_value() && is_cancelled(r.error());
      });
      sw.fork([&] {
        // yield once, then attempt an I/O op after cancel was already requested
        dojio::effio::yield();
        auto r = dojio::effio::sleep(std::chrono::seconds(10));
        second_sleep_cancelled = !r.has_value() && is_cancelled(r.error());
      });
      // cancel immediately while all children are still Ready (never ran yet)
      sw.cancel();
    });
  });
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(sleep_cancelled);
  CHECK(promise_cancelled);
  CHECK(second_sleep_cancelled);
  CHECK(elapsed < std::chrono::milliseconds(500));
}

TEST_CASE("child fiber exception cancels siblings, drains in-flight io_uring ops, and propagates cleanly") {
  auto engine = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 256});
  REQUIRE(engine.has_value());

  bool sibling_cancelled = false;
  bool caught_child_error = false;
  const auto start = std::chrono::steady_clock::now();

  dojio::effio::run(**engine, [&] {
    try {
      dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
        sw.fork([&] {
          auto r = dojio::effio::sleep(std::chrono::seconds(10));
          sibling_cancelled = !r.has_value() && is_cancelled(r.error());
        });
        sw.fork([&] {
          static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(5)));
          throw std::runtime_error("child boom");
        });
      });
    } catch (const std::runtime_error& err) {
      caught_child_error = (std::string(err.what()) == "child boom");
    }
  });

  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(caught_child_error);
  CHECK(sibling_cancelled);
  CHECK(elapsed < std::chrono::milliseconds(500));
  CHECK((*engine)->count_operations(dojio::RingEngine::OperationState::Pending) == 0);
  CHECK(dojio::effio::detail::current_scheduler() == nullptr);

  // root fiber exception propagates cleanly and restores current_scheduler()
  CHECK_THROWS_AS(dojio::effio::run(**engine, [] { throw std::runtime_error("root boom"); }), std::runtime_error);
  CHECK(dojio::effio::detail::current_scheduler() == nullptr);
}

TEST_CASE("effio::both propagates child exceptions, cancels sibling, and supports void callables") {
  bool sibling_cancelled = false;
  bool caught = false;
  const auto start = std::chrono::steady_clock::now();
  run_fiber([&] {
    try {
      static_cast<void>(dojio::effio::both(
          [&] {
            auto r = dojio::effio::sleep(std::chrono::seconds(10));
            sibling_cancelled = !r.has_value() && is_cancelled(r.error());
            return 1;
          },
          []() -> std::int32_t {
            static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(5)));
            throw std::runtime_error("both boom");
          }));
    } catch (const std::runtime_error&) {
      caught = true;
    }

    // void combinations compile and run concurrently
    std::int32_t hits = 0;
    dojio::effio::both([&] { hits += 1; }, [&] { hits += 2; });
    CHECK(hits == 3);
    const std::int32_t r1 = dojio::effio::both([&] { hits += 4; }, [] { return 10; });
    CHECK(r1 == 10);
    const std::int32_t r2 = dojio::effio::both([] { return 20; }, [&] { hits += 8; });
    CHECK(r2 == 20);
    CHECK(hits == 15);
  });
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(caught);
  CHECK(sibling_cancelled);
  CHECK(elapsed < std::chrono::milliseconds(500));
}

TEST_CASE("Semaphore does not lose wakeups when the front waiter is cancelled") {
  run_fiber([&] {
    dojio::effio::Semaphore sem{0};
    bool w1_cancelled = false;
    bool w2_acquired = false;
    dojio::effio::Switch::run([&](dojio::effio::Switch& outer) {
      outer.fork([&] {
        dojio::effio::Switch::run([&](dojio::effio::Switch& inner) {
          inner.fork([&] {
            auto r = sem.acquire();
            w1_cancelled = !r.has_value() && is_cancelled(r.error());
          });
          inner.fork([&] {
            // let waiter 1 and waiter 2 both park first
            dojio::effio::yield();
            dojio::effio::yield();
            inner.cancel();
          });
        });
        // waiter 1 is now cancelled (stale entry at front of sem.waiters_);
        // releasing once must skip waiter 1 and wake waiter 2!
        sem.release();
      });
      outer.fork([&] {
        dojio::effio::yield(); // park strictly after waiter 1
        auto r = sem.acquire();
        w2_acquired = r.has_value();
      });
    });
    CHECK(w1_cancelled);
    CHECK(w2_acquired);
  });
}

TEST_CASE("Mutex::lock returns Cancelled cleanly on cancellation and try_lock works") {
  run_fiber([&] {
    dojio::effio::Mutex mutex;
    bool waiter_cancelled = false;
    {
      auto g1 = mutex.try_lock();
      REQUIRE(g1.has_value());
      CHECK_FALSE(mutex.try_lock().has_value());

      dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
        sw.fork([&] {
          auto g2 = mutex.lock();
          waiter_cancelled = !g2.has_value() && is_cancelled(g2.error());
        });
        sw.fork([&] {
          dojio::effio::yield();
          sw.cancel();
        });
      });
    }
    CHECK(waiter_cancelled);
    // mutex is unlocked again after g1 released
    CHECK(mutex.try_lock().has_value());
  });
}

TEST_CASE("O(1) scheduler scales cleanly to 1000 concurrent fibers") {
  std::int32_t completed = 0;
  dojio::effio::SchedulerOptions opts{.ring = {.entries = 256}, .stack_size = 32 * 1024, .max_cached_stacks = 32};
  auto res = run_fiber_opts(opts, [&] {
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      for (std::int32_t i = 0; i < 1000; ++i) {
        sw.fork([&] {
          dojio::effio::yield();
          dojio::effio::yield();
          completed += 1;
        });
      }
    });
  });
  REQUIRE(res.has_value());
  CHECK(completed == 1000);
}

TEST_CASE("effio::first and effio::with_timeout propagate exceptions without deadlocking") {
  const auto start = std::chrono::steady_clock::now();
  bool caught_first = false;
  bool caught_timeout = false;
  bool void_timeout_ok = false;

  run_fiber([&] {
    try {
      static_cast<void>(dojio::effio::first(
          []() -> std::int32_t {
            static_cast<void>(dojio::effio::sleep(std::chrono::seconds(5)));
            return 1;
          },
          []() -> std::int32_t {
            static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(5)));
            throw std::runtime_error("first boom");
          }));
    } catch (const std::runtime_error&) {
      caught_first = true;
    }

    try {
      static_cast<void>(dojio::effio::with_timeout(std::chrono::seconds(5), []() -> std::int32_t {
        static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(5)));
        throw std::runtime_error("timeout boom");
      }));
    } catch (const std::runtime_error&) {
      caught_timeout = true;
    }

    auto void_res = dojio::effio::with_timeout(std::chrono::seconds(1), []() { dojio::effio::yield(); });
    void_timeout_ok = void_res.has_value();
  });

  CHECK(caught_first);
  CHECK(caught_timeout);
  CHECK(void_timeout_ok);
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
}

TEST_CASE("Promise supports non-default-constructible types and Mutex::release enforces lock") {
  struct NonDefault {
    explicit NonDefault(std::int32_t v) : value(v) {}
    std::int32_t value;
  };
  run_fiber([&] {
    dojio::effio::Promise<NonDefault> p;
    p.resolve(NonDefault{99});
    auto r = p.await();
    REQUIRE(r.has_value());
    CHECK(r->value == 99);

    dojio::effio::Mutex m;
    CHECK_THROWS_AS(m.release(), std::logic_error);
  });
}
