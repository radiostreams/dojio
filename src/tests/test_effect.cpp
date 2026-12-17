#include <doctest/doctest.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include <dojio/effect.hpp>

#include "c_compat_helper.h"

namespace {

struct Ask {
  std::int32_t x = 0;
  using result_type = std::int32_t;
};

struct Get {
  using result_type = std::int32_t;
};

struct Put {
  std::int32_t v = 0;
  using result_type = void;
};

struct Yield {
  using result_type = void;
};

struct YieldInt {
  std::int32_t value = 0;
  using result_type = void;
};

struct AddEffect {
  std::int32_t step = 0;
  using result_type = std::int32_t;
};

struct EffectA {
  std::int32_t id = 0;
  using result_type = std::int32_t;
};

struct EffectB {
  std::int32_t id = 0;
  using result_type = std::int32_t;
};

/// RAII guard counting destructor runs (to verify unwinds).
struct ScopeGuard {
  std::int32_t& counter;
  ~ScopeGuard() { counter += 1; }
};

} // namespace

TEST_CASE("basic try_with / match_with: payload effects, retc, void effect and void body") {
  // try_with with identity retc: perform returns the resumed value
  const std::int32_t r = dojio::effio::deep::try_with(
      [] { return dojio::effio::perform(Ask{21}) * 2; },
      dojio::effio::handlers(dojio::effio::on<Ask>([](Ask a, auto& k) { return std::move(k).resume(a.x + 1); })));
  CHECK(r == 44);

  // match_with with a retc transformation
  const std::int32_t r2 = dojio::effio::deep::match_with(
      [] { return dojio::effio::perform(Ask{10}); }, [](std::int32_t v) { return v * 100; },
      dojio::effio::handlers(dojio::effio::on<Ask>([](Ask a, auto& k) { return std::move(k).resume(a.x); })));
  CHECK(r2 == 1000);

  // void effect in a void body
  bool ran = false;
  dojio::effio::deep::try_with(
      [&] {
        dojio::effio::perform(Put{5});
        ran = true;
      },
      dojio::effio::handlers(dojio::effio::on<Put>([](Put, auto& k) { std::move(k).resume(); })));
  CHECK(ran);
}

TEST_CASE("state effect (Get/Put) across nested helper functions proves uncolored deep perform") {
  auto helper = [](std::int32_t x) { return dojio::effio::perform(Get{}) + x; };
  std::int32_t state = 0;
  const std::int32_t r = dojio::effio::deep::try_with(
      [&] {
        dojio::effio::perform(Put{10});
        const std::int32_t a = helper(1); // 10 + 1
        dojio::effio::perform(Put{20});
        const std::int32_t b = helper(2); // 20 + 2
        return a + b;                     // 33
      },
      dojio::effio::handlers(dojio::effio::on<Get>([&](Get, auto& k) { return std::move(k).resume(state); }),
                             dojio::effio::on<Put>([&](Put p, auto& k) {
                               state = p.v;
                               return std::move(k).resume();
                             })));
  CHECK(r == 33);
  CHECK(state == 20);
}

TEST_CASE("escaping continuations: two computations interleaved from a manual round-robin queue") {
  std::deque<dojio::effio::Continuation<void, void>> ready;
  std::int32_t a = 0;
  std::int32_t b = 0;
  auto body_a = [&] {
    for (std::int32_t i = 0; i < 5; ++i) {
      dojio::effio::perform(Yield{});
      a += 1;
    }
  };
  auto body_b = [&] {
    for (std::int32_t i = 0; i < 3; ++i) {
      dojio::effio::perform(Yield{});
      b += 1;
    }
  };
  auto park = [&](Yield, auto& k) { ready.push_back(std::move(k)); };
  // both bodies park on their first Yield: try_with (void result) returns while
  // the continuations are alive in the queue
  dojio::effio::deep::try_with(body_a, dojio::effio::handlers(dojio::effio::on<Yield>(park)));
  dojio::effio::deep::try_with(body_b, dojio::effio::handlers(dojio::effio::on<Yield>(park)));
  CHECK(ready.size() == 2);
  while (!ready.empty()) {
    auto k = std::move(ready.front());
    ready.pop_front();
    std::move(k).resume();
  }
  CHECK(a == 5);
  CHECK(b == 3);
}

TEST_CASE("nested handler delegation: inner handles B, delegates A to the outer handler, stays active afterwards") {
  std::vector<std::int32_t> a_seen;
  auto inner = [&] {
    return dojio::effio::deep::try_with(
        [&] {
          const std::int32_t x = dojio::effio::perform(EffectA{1}); // delegated to outer
          const std::int32_t y = dojio::effio::perform(EffectB{2}); // handled by inner
          const std::int32_t z = dojio::effio::perform(EffectA{3}); // delegated again
          return x * 100 + y * 10 + z;
        },
        dojio::effio::handlers(
            dojio::effio::on<EffectB>([](EffectB e, auto& k) { return std::move(k).resume(e.id); })));
  };
  const std::int32_t r =
      dojio::effio::deep::try_with(inner, dojio::effio::handlers(dojio::effio::on<EffectA>([&](EffectA e, auto& k) {
                                     a_seen.push_back(e.id);
                                     return std::move(k).resume(e.id);
                                   })));
  CHECK(r == 123);
  CHECK(a_seen == std::vector<std::int32_t>({1, 3}));
}

TEST_CASE("dynamic unhandled delegation: inner handles EffectA{id==1}, delegates EffectA{id==2} to the outer handler") {
  auto inner = [&] {
    return dojio::effio::deep::try_with(
        [&] {
          const std::int32_t x = dojio::effio::perform(EffectA{1});
          const std::int32_t y = dojio::effio::perform(EffectA{2});
          return x + y;
        },
        dojio::effio::handlers(
            dojio::effio::on<EffectA>([](EffectA e, auto& k) -> std::variant<std::int32_t, dojio::effio::UnhandledTag> {
              if (e.id == 1) {
                return std::move(k).resume(e.id);
              }
              return dojio::effio::unhandled;
            })));
  };
  const std::int32_t r =
      dojio::effio::deep::try_with(inner, dojio::effio::handlers(dojio::effio::on<EffectA>(
                                              [](EffectA e, auto& k) { return std::move(k).resume(100 + e.id); })));
  CHECK(r == 103); // 1 + 102
}

TEST_CASE("shallow generator: lazy pull from a recursive traversal, early stop runs every destructor") {
  std::int32_t guards = 0;
  std::function<void(std::int32_t)> traverse = [&](std::int32_t n) {
    ScopeGuard g{guards};
    if (n <= 0) {
      return;
    }
    dojio::effio::perform(YieldInt{n});
    traverse(n - 1);
    traverse(n - 1);
  };

  std::optional<dojio::effio::shallow::ShallowContinuation<void, void>> current =
      dojio::effio::shallow::fiber([&] { traverse(3); });
  std::vector<std::int32_t> got;
  // pull exactly 4 values depth-first (3, 2, 1, 1), then drop the continuation
  // mid-traversal
  for (std::int32_t pulled = 0; pulled < 4; ++pulled) {
    const std::int32_t v = dojio::effio::shallow::continue_with(
        std::move(*current), [] { return -1; },
        dojio::effio::handlers(dojio::effio::on<YieldInt>([&](YieldInt y, auto& k) {
          got.push_back(y.value);
          current.emplace(std::move(k));
          return y.value;
        })));
    CHECK(v == got.back());
  }
  CHECK(got == std::vector<std::int32_t>({3, 2, 1, 1}));
  const std::int32_t guards_before_drop = guards;
  // the traverse(0) calls and the first traverse(1) frame already returned
  CHECK(guards_before_drop == 3);
  // dropping the continuation unwinds the suspended stack: the three live frames
  // (traverse(3), traverse(2) and the active traverse(1)) run their destructors
  current.reset();
  CHECK(guards == 6);

  // full drain of another generator runs to completion (retc sentinel)
  std::optional<dojio::effio::shallow::ShallowContinuation<void, void>> full =
      dojio::effio::shallow::fiber([&] { traverse(2); });
  std::vector<std::int32_t> all;
  for (;;) {
    const std::int32_t v = dojio::effio::shallow::continue_with(
        std::move(*full), [] { return -1; },
        dojio::effio::handlers(dojio::effio::on<YieldInt>([&](YieldInt y, auto& k) {
          all.push_back(y.value);
          full.emplace(std::move(k));
          return y.value;
        })));
    if (v == -1) {
      break; // the body returned: retc was applied
    }
  }
  CHECK(all == std::vector<std::int32_t>({2, 1, 1}));
}

TEST_CASE("RAII unwind on a dropped Continuation and on explicit discontinue()") {
  struct PingVoid {
    using result_type = void;
  };
  std::int32_t destructed = 0;

  // case 1: the clause parks the continuation and try_with returns; dropping the
  // continuation without resuming unwinds the suspended stack exactly once
  std::optional<dojio::effio::Continuation<void, void>> kept;
  dojio::effio::deep::try_with(
      [&] {
        ScopeGuard g{destructed};
        dojio::effio::perform(PingVoid{});
      },
      dojio::effio::handlers(dojio::effio::on<PingVoid>([&](PingVoid, auto& k) { kept.emplace(std::move(k)); })));
  REQUIRE(kept.has_value());
  REQUIRE(kept->valid());
  kept.reset();
  CHECK(destructed == 1);

  // case 2: explicit discontinue() also unwinds exactly once
  std::optional<dojio::effio::Continuation<void, void>> kept2;
  dojio::effio::deep::try_with(
      [&] {
        ScopeGuard g{destructed};
        dojio::effio::perform(PingVoid{});
      },
      dojio::effio::handlers(dojio::effio::on<PingVoid>([&](PingVoid, auto& k) { kept2.emplace(std::move(k)); })));
  REQUIRE(kept2.has_value());
  std::move(*kept2).discontinue();
  CHECK(destructed == 2);
  CHECK_FALSE(kept2->valid());
}

TEST_CASE("discontinue_with_exception rethrows the given exception at the perform() site") {
  struct Boom {};
  struct Ping {
    using result_type = std::int32_t;
  };
  bool caught = false;
  std::optional<dojio::effio::Continuation<std::int32_t, void>> kept;
  dojio::effio::deep::try_with(
      [&] {
        try {
          static_cast<void>(dojio::effio::perform(Ping{}));
        } catch (const Boom&) {
          caught = true;
        }
      },
      dojio::effio::handlers(dojio::effio::on<Ping>([&](Ping, auto& k) { kept.emplace(std::move(k)); })));
  REQUIRE(kept.has_value());
  static_cast<void>(std::move(*kept).discontinue_with_exception(std::make_exception_ptr(Boom{})));
  CHECK(caught);
}

TEST_CASE("one-shot safety: moving a Continuation invalidates the moved-from object") {
  struct PingVoid {
    using result_type = void;
  };
  bool resumed_value_seen = false;
  std::optional<dojio::effio::Continuation<void, void>> kept;
  dojio::effio::deep::try_with(
      [&] {
        dojio::effio::perform(PingVoid{});
        resumed_value_seen = true;
      },
      dojio::effio::handlers(dojio::effio::on<PingVoid>([&](PingVoid, auto& k) { kept.emplace(std::move(k)); })));
  REQUIRE(kept.has_value());
  auto moved = std::move(*kept);
  CHECK_FALSE(kept->valid());
  CHECK(moved.valid());
  std::move(moved).resume();
  CHECK(resumed_value_seen);
  CHECK_FALSE(moved.valid());
}

namespace {

struct AddCtx {
  std::int32_t sum = 0;
  std::int32_t calls = 0;
};

extern "C" int add_cb(void* vctx, int step) {
  auto* ctx = static_cast<AddCtx*>(vctx);
  ctx->calls += 1;
  // perform an effect from inside the C callback; suspend and resume back into C
  const std::int32_t r = dojio::effio::c_callback_boundary(
      [&] { return dojio::effio::perform(AddEffect{static_cast<std::int32_t>(step)}); }, -1);
  ctx->sum += r;
  return r;
}

extern "C" int add_cb_unwind(void* vctx, int step) {
  auto* ctx = static_cast<AddCtx*>(vctx);
  ctx->calls += 1;
  // the c_callback_boundary catches the FiberUnwind of a discontinue happening
  // while suspended here, and returns -1 so the C library cleans up and returns
  return dojio::effio::c_callback_boundary(
      [&] { return dojio::effio::perform(AddEffect{static_cast<std::int32_t>(step)}); }, -1);
}

} // namespace

TEST_CASE("C callback re-entrancy: perform/resume suspends and resumes inside a C library frame") {
  AddCtx ctx{};
  const std::int32_t total = dojio::effio::deep::match_with(
      [&] { return dojio_c_test_with_callback(5, &add_cb, &ctx); }, [](std::int32_t v) { return v; },
      dojio::effio::handlers(
          dojio::effio::on<AddEffect>([](AddEffect e, auto& k) { return std::move(k).resume(e.step * 10); })));
  // the C function returned the sum of the callback results: 0+10+20+30+40
  CHECK(total == 100);
  CHECK(ctx.sum == 100);
  CHECK(ctx.calls == 5);
}

TEST_CASE("c_callback_boundary unwind: discontinue inside a C callback returns -1, frees the C heap buffer, unwinds "
          "C++ cleanly") {
  AddCtx ctx{};
  std::optional<dojio::effio::Continuation<std::int32_t, std::int32_t>> kept;
  const std::int32_t r = dojio::effio::deep::match_with(
      [&] {
        const int t = dojio_c_test_with_callback(5, &add_cb_unwind, &ctx);
        // the deferred unwind recorded by c_callback_boundary completes here
        dojio::effio::check_pending_unwind();
        return t;
      },
      [](std::int32_t v) { return v; },
      dojio::effio::handlers(dojio::effio::on<AddEffect>([&](AddEffect e, auto& k) -> std::int32_t {
        if (e.step < 2) {
          return std::move(k).resume(e.step * 10);
        }
        // discontinue while the fiber is suspended inside the C callback frame
        std::move(k).discontinue();
        return -999;
      })));
  // the clause discontinued the continuation: its return value is the result
  CHECK(r == -999);
  CHECK(ctx.calls == 3); // steps 0, 1 resumed; step 2 discontinued
  // dojio_c_test_with_callback observed cb == -1, freed its malloc'd buffer
  // (any leak would be reported by LeakSanitizer) and returned -1 to the body,
  // whose pending unwind then completed the C++ RAII unwinding without terminate
}

TEST_CASE("configurable StackOptions: a 1 MiB stack runs a 512 KiB C frame inside try_with") {
  const std::int32_t expected = dojio_c_test_big_frame_512k(7);
  const std::int32_t r = dojio::effio::deep::try_with(
      [] { return dojio_c_test_big_frame_512k(7); },
      dojio::effio::handlers(dojio::effio::on<Yield>([](Yield, auto& k) { return std::move(k).resume(); })),
      dojio::effio::StackOptions{.stack_size = 1024 * 1024});
  CHECK(r == expected);

  // the thread default can be changed too
  dojio::effio::set_default_stack_size(64 * 1024);
  CHECK(dojio::effio::default_stack_size() == 64 * 1024);
  dojio::effio::set_default_stack_size(dojio::detail::context::k_default_stack_size);
}

TEST_CASE("void and bool clauses calling discontinue() or shallow completion do not UAF") {
  struct AbortEffect {
    using result_type = void;
  };
  std::int32_t guards = 0;

  // void deep clause calling discontinue()
  dojio::effio::deep::try_with(
      [&] {
        ScopeGuard g{guards};
        dojio::effio::perform(AbortEffect{});
      },
      dojio::effio::handlers(dojio::effio::on<AbortEffect>([](AbortEffect, auto& k) { std::move(k).discontinue(); })));
  CHECK(guards == 1);

  // bool deep clause calling discontinue() and returning true
  dojio::effio::deep::try_with(
      [&] {
        ScopeGuard g{guards};
        dojio::effio::perform(AbortEffect{});
      },
      dojio::effio::handlers(dojio::effio::on<AbortEffect>([](AbortEffect, auto& k) -> bool {
        std::move(k).discontinue();
        return true;
      })));
  CHECK(guards == 2);

  // void shallow clause resuming to completion inside continue_with
  bool finished = false;
  auto k0 = dojio::effio::shallow::fiber([&] {
    ScopeGuard g{guards};
    dojio::effio::perform(AbortEffect{});
    finished = true;
  });
  dojio::effio::shallow::continue_with(
      std::move(k0), [] {}, dojio::effio::handlers(dojio::effio::on<AbortEffect>([](AbortEffect, auto& k) {
        dojio::effio::shallow::continue_with(std::move(k), [] {}, dojio::effio::handlers());
      })));
  CHECK(finished);
  CHECK(guards == 3);
}

TEST_CASE("dynamic delegation preserves move-only and non-trivial effect payloads") {
  struct MoveOnlyEffect {
    dojio::BoxPtr<std::string> payload;
    using result_type = std::string;
  };
  struct StringEffect {
    std::string text;
    using result_type = std::string;
  };

  // move-only effect accepted by reference in inner delegating clause
  const std::string res1 = dojio::effio::deep::try_with(
      [] {
        return dojio::effio::deep::try_with(
            [] {
              const std::string a =
                  dojio::effio::perform(MoveOnlyEffect{dojio::BoxPtr<std::string>::make("inner-val")});
              const std::string b =
                  dojio::effio::perform(MoveOnlyEffect{dojio::BoxPtr<std::string>::make("outer-val")});
              return a + "+" + b;
            },
            dojio::effio::handlers(dojio::effio::on<MoveOnlyEffect>(
                [](MoveOnlyEffect& e, auto& k) -> std::variant<std::string, dojio::effio::UnhandledTag> {
                  if (e.payload && *e.payload == "inner-val") {
                    return std::move(k).resume("handled:" + *e.payload);
                  }
                  return dojio::effio::unhandled;
                })));
      },
      dojio::effio::handlers(dojio::effio::on<MoveOnlyEffect>([](MoveOnlyEffect e, auto& k) {
        REQUIRE(static_cast<bool>(e.payload));
        return std::move(k).resume("outer:" + *e.payload);
      })));
  CHECK(res1 == "handled:inner-val+outer:outer-val");

  // copyable non-trivial std::string effect taken by value in delegating clause
  const std::string res2 = dojio::effio::deep::try_with(
      [] {
        return dojio::effio::deep::try_with(
            [] { return dojio::effio::perform(StringEffect{"preserved-string-payload"}); },
            dojio::effio::handlers(dojio::effio::on<StringEffect>(
                [](StringEffect e, auto& k) -> std::variant<std::string, dojio::effio::UnhandledTag> {
                  static_cast<void>(e);
                  static_cast<void>(k);
                  return dojio::effio::unhandled;
                })));
      },
      dojio::effio::handlers(
          dojio::effio::on<StringEffect>([](StringEffect e, auto& k) { return std::move(k).resume(e.text); })));
  CHECK(res2 == "preserved-string-payload");
}

TEST_CASE("tail-resumptive deep handlers run 50000 effects in O(1) stack space") {
  constexpr std::int32_t k_iters = 50000;
  // 1-arg value clauses inside a tight 64 KiB stack (non-tail recursion would overflow)
  std::int32_t state = 0;
  const std::int32_t sum1 = dojio::effio::deep::try_with(
      [&] {
        std::int32_t total = 0;
        for (std::int32_t i = 0; i < k_iters; ++i) {
          dojio::effio::perform(Put{i});
          total += (dojio::effio::perform(Get{}) == i) ? 1 : 0;
        }
        return total;
      },
      dojio::effio::handlers(dojio::effio::on<Get>([&](Get) { return state; }),
                             dojio::effio::on<Put>([&](Put p) { state = p.v; })),
      dojio::effio::StackOptions{.stack_size = 64 * 1024});
  CHECK(sum1 == k_iters);
  CHECK(state == k_iters - 1);

  // 2-arg resume_tail() with conditional early abort in variant<int, TailResumeTag>
  const std::int32_t aborted = dojio::effio::deep::try_with(
      [&] {
        std::int32_t acc = 0;
        for (std::int32_t i = 0; i < k_iters; ++i) {
          acc += dojio::effio::perform(Ask{i});
        }
        return acc;
      },
      dojio::effio::handlers(
          dojio::effio::on<Ask>([](Ask a, auto& k) -> std::variant<std::int32_t, dojio::effio::TailResumeTag> {
            if (a.x == 40000) {
              return -42; // abort without resuming; k is discontinued cleanly
            }
            return std::move(k).resume_tail(1);
          })),
      dojio::effio::StackOptions{.stack_size = 64 * 1024});
  CHECK(aborted == -42);
}

TEST_CASE("match_with and shallow continue_with support non-void body with void retc") {
  std::int32_t observed = 0;
  dojio::effio::deep::match_with([] { return dojio::effio::perform(Ask{21}) * 2; },
                                 [&](std::int32_t v) { observed = v; },
                                 dojio::effio::handlers(dojio::effio::on<Ask>([](Ask a) { return a.x; })));
  CHECK(observed == 42);

  std::int32_t shallow_observed = 0;
  auto sk = dojio::effio::shallow::fiber([] { return 99; });
  dojio::effio::shallow::continue_with(
      std::move(sk), [&](std::int32_t v) { shallow_observed = v; }, dojio::effio::handlers());
  CHECK(shallow_observed == 99);
}

TEST_CASE("unhandled top-level effect and throwing retc unwind and destroy segment without leaks") {
  struct UnknownEffect {
    using result_type = void;
  };
  std::int32_t guards = 0;
  CHECK_THROWS_AS(dojio::effio::deep::try_with(
                      [&] {
                        ScopeGuard g{guards};
                        dojio::effio::perform(UnknownEffect{});
                      },
                      dojio::effio::handlers()),
                  std::logic_error);
  CHECK(guards == 1);

  CHECK_THROWS_AS(dojio::effio::deep::match_with(
                      [] { return 7; }, [](std::int32_t) -> std::int32_t { throw std::runtime_error("retc boom"); },
                      dojio::effio::handlers()),
                  std::runtime_error);
}

TEST_CASE("check_pending_unwind clears pending_c_exception after rethrow and supports void c_callback_boundary") {
  bool rethrown_once = false;
  bool rethrown_twice = false;
  dojio::effio::deep::try_with(
      [&] {
        dojio::effio::c_callback_boundary([] { throw std::runtime_error("c-cb-error"); });
        try {
          dojio::effio::check_pending_unwind();
        } catch (const std::runtime_error&) {
          rethrown_once = true;
        }
        try {
          dojio::effio::check_pending_unwind();
        } catch (...) {
          rethrown_twice = true;
        }
      },
      dojio::effio::handlers());
  CHECK(rethrown_once);
  CHECK_FALSE(rethrown_twice);
}

TEST_CASE("Continuation::resume converts argument to effect's result_type without type confusion") {
  struct GetU64 {
    using result_type = std::uint64_t;
  };
  struct GetStr {
    using result_type = std::string;
  };

  const std::string out = dojio::effio::deep::try_with(
      []() -> std::string {
        const std::uint64_t n = dojio::effio::perform(GetU64{});
        const std::string s = dojio::effio::perform(GetStr{});
        return s + ":" + std::to_string(n);
      },
      dojio::effio::handlers(dojio::effio::on<GetU64>([](GetU64, auto& k) { return std::move(k).resume(42); }),
                             dojio::effio::on<GetStr>([](GetStr, auto& k) { return std::move(k).resume("hello"); })));
  CHECK(out == "hello:42");
}

TEST_CASE("Unstarted shallow::fiber can be destroyed or discontinued safely") {
  bool body_ran = false;
  {
    auto k = dojio::effio::shallow::fiber([&] { body_ran = true; });
    CHECK(k.valid());
  }
  CHECK_FALSE(body_ran);

  auto k2 = dojio::effio::shallow::fiber([&] { body_ran = true; });
  CHECK(k2.valid());
  std::move(k2).discontinue();
  CHECK_FALSE(body_ran);
}

TEST_CASE("deep::match_with pops current handler before invoking retc") {
  struct Ping {
    using result_type = std::int32_t;
  };
  const std::int32_t outer = dojio::effio::deep::try_with(
      [] {
        return dojio::effio::deep::match_with(
            [] { return 10; }, [](std::int32_t v) { return v + dojio::effio::perform(Ping{}); },
            dojio::effio::handlers(dojio::effio::on<Ping>([](Ping, auto& k) { return std::move(k).resume(1); })));
      },
      dojio::effio::handlers(dojio::effio::on<Ping>([](Ping, auto& k) { return std::move(k).resume(100); })));
  // retc must reach the outer handler (100), not recurse into the inner handler (1)
  CHECK(outer == 110);
}

TEST_CASE("Non-void deep::try_with keeps parked continuation alive across handler return") {
  struct Park {
    using result_type = std::int32_t;
  };
  std::optional<dojio::effio::Continuation<std::int32_t, std::int32_t>> parked;
  const std::int32_t first = dojio::effio::deep::try_with(
      []() -> std::int32_t {
        const std::int32_t x = dojio::effio::perform(Park{});
        return x * 2;
      },
      dojio::effio::handlers(dojio::effio::on<Park>([&](Park, auto& k) -> std::int32_t {
        parked.emplace(std::move(k));
        return -1;
      })));
  CHECK(first == -1);
  REQUIRE(parked.has_value());
  CHECK(parked->valid());
  const std::int32_t resumed = std::move(*parked).resume(21);
  CHECK(resumed == 42);
}
