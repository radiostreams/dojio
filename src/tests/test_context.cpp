#include <doctest/doctest.h>

#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <dojio/effect_context.hpp>

#include "c_compat_helper.h"

namespace ctx = dojio::detail::context;

namespace {

/// Shared state of one worker context: its stack, its SwitchState and the saved
/// context of whoever it jumps back to.
struct Worker {
  ctx::PooledStack stack{};
  ctx::SwitchState switch_state{};
  ctx::Context saved_ctx{};
  ctx::SwitchState* caller_state = nullptr;
  std::int32_t counter = 0;
  std::int32_t last_data = 0;
  bool stop = false;
};

/// Entry function of a ping-pong worker: MUST never return (ends with
/// switch_context_final).
void pingpong_entry(ctx::Transfer incoming) noexcept {
  auto* self = static_cast<Worker*>(incoming.data);
  self->saved_ctx = incoming.from;
  ctx::enter_new_context(*self->caller_state);
  self->counter += 1; // the initial entry counts
  for (;;) {
    const ctx::Transfer back = ctx::switch_context(self->switch_state, *self->caller_state, self->saved_ctx, self);
    self->saved_ctx = back.from;
    self->last_data = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(back.data));
    self->counter += 1; // every resume counts
    if (self->stop) {
      break;
    }
  }
  ctx::switch_context_final(*self->caller_state, self->saved_ctx, self);
}

/// Starts a worker on its own pooled stack and returns after the first switch into it.
ctx::Transfer start_worker(ctx::StackPool& pool, ctx::SwitchState& caller_state, Worker& worker, ctx::EntryFn entry) {
  worker.stack = pool.acquire();
  worker.switch_state.bounds = ctx::StackBounds{worker.stack.usable_bottom, worker.stack.usable_size};
  worker.caller_state = &caller_state;
  worker.saved_ctx = dojio_make_context(worker.stack.usable_top, worker.stack.usable_size, entry);
  return ctx::switch_context(caller_state, worker.switch_state, worker.saved_ctx, &worker);
}

/// Runs `fn` on a fresh pooled stack inside a one-shot worker context, then returns
/// to the caller. fn receives the Worker (for saving the return context) and runs to
/// completion before the final switch out.
template <typename Fn> void run_on_stack(ctx::StackPool& pool, ctx::SwitchState& main_state, Fn&& fn) {
  struct FnWorker {
    explicit FnWorker(Fn f) : fn(std::move(f)) {}
    ctx::PooledStack stack{};
    ctx::SwitchState switch_state{};
    ctx::Context saved_ctx{};
    ctx::SwitchState* caller_state = nullptr;
    Fn fn;
  };
  struct Entry {
    static void run(ctx::Transfer incoming) noexcept {
      auto* self = static_cast<FnWorker*>(incoming.data);
      self->saved_ctx = incoming.from;
      ctx::enter_new_context(*self->caller_state);
      self->fn(self);
      ctx::switch_context_final(*self->caller_state, self->saved_ctx, self);
    }
  };
  auto* worker = new FnWorker{std::forward<Fn>(fn)};
  worker->stack = pool.acquire();
  worker->switch_state.bounds = ctx::StackBounds{worker->stack.usable_bottom, worker->stack.usable_size};
  worker->caller_state = &main_state;
  worker->saved_ctx = dojio_make_context(worker->stack.usable_top, worker->stack.usable_size, &Entry::run);
  static_cast<void>(ctx::switch_context(main_state, worker->switch_state, worker->saved_ctx, worker));
  ctx::PooledStack stack = std::move(worker->stack);
  delete worker;
  pool.release(std::move(stack));
}

} // namespace

TEST_CASE("basic ping-pong between the main context and a worker context") {
  ctx::StackPool pool{};
  ctx::SwitchState main_state{};
  Worker worker{};
  ctx::Transfer t = start_worker(pool, main_state, worker, &pingpong_entry);
  worker.saved_ctx = t.from;
  CHECK(worker.counter == 1);
  for (std::int32_t i = 0; i < 100; ++i) {
    t = ctx::switch_context(main_state, worker.switch_state, worker.saved_ctx,
                            reinterpret_cast<void*>(static_cast<std::uintptr_t>(i)));
    worker.saved_ctx = t.from;
    CHECK(worker.last_data == i);
  }
  CHECK(worker.counter == 101);
  // tell the worker to exit, then let it run its final switch out
  worker.stop = true;
  static_cast<void>(ctx::switch_context(main_state, worker.switch_state, worker.saved_ctx, nullptr));
  CHECK(worker.counter == 102);
  pool.release(std::move(worker.stack));
}

TEST_CASE("callee-saved registers and FP state are preserved across switches") {
  ctx::StackPool pool{};
  ctx::SwitchState main_state{};
  Worker worker{};
  ctx::Transfer t = start_worker(pool, main_state, worker, &pingpong_entry);
  worker.saved_ctx = t.from;

  // volatile locals force the values into registers/stack slots across the calls
  volatile std::uint64_t a = 0x1122334455667788ULL;
  volatile std::uint64_t b = 0x8877665544332211ULL;
  volatile double d0 = 3.141592653589793;
  volatile double d1 = 2.718281828459045;
  volatile std::uint64_t c = 0xDEADBEEFCAFEF00DULL;
  for (std::int32_t i = 0; i < 50; ++i) {
    t = ctx::switch_context(main_state, worker.switch_state, worker.saved_ctx, nullptr);
    worker.saved_ctx = t.from;
    CHECK(a == 0x1122334455667788ULL);
    CHECK(b == 0x8877665544332211ULL);
    CHECK(c == 0xDEADBEEFCAFEF00DULL);
    CHECK(d0 == 3.141592653589793);
    CHECK(d1 == 2.718281828459045);
  }
  worker.stop = true;
  static_cast<void>(ctx::switch_context(main_state, worker.switch_state, worker.saved_ctx, nullptr));
  pool.release(std::move(worker.stack));
}

TEST_CASE("C ABI compatibility: libc calls, large C frames and FP math inside a fiber stack") {
  ctx::StackPool pool{};
  ctx::SwitchState main_state{};
  const std::int32_t seed = 12345;
  const std::int32_t expected = dojio_c_test_large_stack_and_math(seed, 0);

  struct Result {
    std::int32_t checksum = 0;
    std::int32_t errno_seen = 0;
  };
  Result result{};
  const int main_errno_before = errno;
  run_on_stack(pool, main_state, [&](auto* self) {
    result.checksum = dojio_c_test_large_stack_and_math(seed, EAGAIN);
    result.errno_seen = errno;
    static_cast<void>(self);
  });
  CHECK(result.checksum == expected);
  CHECK(result.errno_seen == EAGAIN);
  // the errno set inside the fiber did not leak into the main context
  CHECK(errno == main_errno_before);
}

TEST_CASE("per-fiber errno isolation across interleaved contexts") {
  ctx::StackPool pool{};
  ctx::SwitchState main_state{};

  struct ErrnoWorker {
    Worker base{};
    std::int32_t my_errno = 0;
  };
  struct ErrnoEntry {
    static void run(ctx::Transfer incoming) noexcept {
      auto* self = static_cast<ErrnoWorker*>(incoming.data);
      self->base.saved_ctx = incoming.from;
      ctx::enter_new_context(*self->base.caller_state);
      errno = self->my_errno;
      for (std::int32_t i = 0; i < 20; ++i) {
        const ctx::Transfer back =
            ctx::switch_context(self->base.switch_state, *self->base.caller_state, self->base.saved_ctx, self);
        self->base.saved_ctx = back.from;
        // after every resume this fiber must still see its own errno
        if (errno != self->my_errno) {
          self->my_errno = -1; // mark corruption
          break;
        }
      }
      ctx::switch_context_final(*self->base.caller_state, self->base.saved_ctx, self);
    }
  };

  ErrnoWorker w1{};
  ErrnoWorker w2{};
  w1.my_errno = EAGAIN;
  w2.my_errno = ENOENT;
  ctx::Transfer t1 = start_worker(pool, main_state, w1.base, &ErrnoEntry::run);
  w1.base.saved_ctx = t1.from;
  ctx::Transfer t2 = start_worker(pool, main_state, w2.base, &ErrnoEntry::run);
  w2.base.saved_ctx = t2.from;

  errno = EPERM;
  for (std::int32_t i = 0; i < 20; ++i) {
    t1 = ctx::switch_context(main_state, w1.base.switch_state, w1.base.saved_ctx, &w1);
    w1.base.saved_ctx = t1.from;
    t2 = ctx::switch_context(main_state, w2.base.switch_state, w2.base.saved_ctx, &w2);
    w2.base.saved_ctx = t2.from;
    CHECK(errno == EPERM);
  }
  CHECK(w1.my_errno == EAGAIN);
  CHECK(w2.my_errno == ENOENT);
  pool.release(std::move(w1.base.stack));
  pool.release(std::move(w2.base.stack));
}

TEST_CASE("C++ exceptions unwind cleanly inside a worker context") {
  ctx::StackPool pool{};
  ctx::SwitchState main_state{};

  struct Result {
    bool caught = false;
    std::int32_t destructors = 0;
  };
  struct Guard {
    Result* r;
    ~Guard() { r->destructors += 1; }
  };
  Result result{};
  run_on_stack(pool, main_state, [&](auto*) {
    try {
      Guard g{&result};
      throw std::runtime_error("boom");
    } catch (const std::runtime_error& e) {
      result.caught = std::string_view(e.what()) == "boom";
    }
  });
  CHECK(result.caught);
  CHECK(result.destructors == 1);
}

TEST_CASE("nested contexts A -> B -> C -> B -> A hand off correctly") {
  ctx::StackPool pool{};
  ctx::SwitchState main_state{};

  struct Node {
    ctx::PooledStack stack{};
    ctx::SwitchState sw{};
    ctx::Context ctx{};
    ctx::SwitchState* parent_state = nullptr; ///< SwitchState of the context that jumps into us
    Node* next = nullptr;                     ///< successor in the chain (nullptr for the last)
    std::int32_t stage = 0;
  };
  struct NodeEntry {
    static void run(ctx::Transfer incoming) noexcept {
      auto* self = static_cast<Node*>(incoming.data);
      self->ctx = incoming.from;
      ctx::enter_new_context(*self->parent_state);
      self->stage = 1;
      if (self->next != nullptr) {
        Node* n = self->next;
        // descend into the successor; resumed when the chain unwinds back to us
        // (self->ctx keeps the parent's suspended context: that is our way back)
        static_cast<void>(ctx::switch_context(self->sw, n->sw, n->ctx, n));
        self->stage = 2;
      }
      // unwind back to the parent context
      ctx::switch_context_final(*self->parent_state, self->ctx, self);
    }
  };

  Node a{};
  Node b{};
  Node c{};
  a.next = &b;
  b.next = &c;
  c.next = nullptr;
  a.parent_state = &main_state;
  b.parent_state = &a.sw;
  c.parent_state = &b.sw;
  for (Node* n : {&a, &b, &c}) {
    n->stack = pool.acquire();
    n->sw.bounds = ctx::StackBounds{n->stack.usable_bottom, n->stack.usable_size};
    n->ctx = dojio_make_context(n->stack.usable_top, n->stack.usable_size, &NodeEntry::run);
  }
  // main -> A -> B -> C, then C -> B -> A -> main: the single switch_context below
  // returns only when the whole chain has unwound back to main
  const ctx::Transfer t = ctx::switch_context(main_state, a.sw, a.ctx, &a);
  static_cast<void>(t);
  CHECK(a.stage == 2);
  CHECK(b.stage == 2);
  CHECK(c.stage == 1);
  pool.release(std::move(a.stack));
  pool.release(std::move(b.stack));
  pool.release(std::move(c.stack));
}

TEST_CASE("StackPool reuse and configurable stack sizes") {
  ctx::StackPool pool{};
  const std::uint64_t default_size = pool.stack_size();

  // acquire 4 default stacks, release them, re-acquire: cached_count tracks the free list
  std::vector<ctx::PooledStack> stacks;
  for (std::int32_t i = 0; i < 4; ++i) {
    stacks.push_back(pool.acquire());
    CHECK(stacks.back().usable_size == default_size);
  }
  void* first_addr = stacks[0].usable_bottom;
  for (auto& s : stacks) {
    pool.release(std::move(s));
  }
  CHECK(pool.cached_count() == 4);
  std::vector<ctx::PooledStack> again;
  for (std::int32_t i = 0; i < 4; ++i) {
    again.push_back(pool.acquire());
  }
  CHECK(pool.cached_count() == 0);
  // the free list is LIFO: the last released stack (stacks[3]) comes back first
  const bool reused = (again[0].usable_bottom == stacks[3].usable_bottom) || (again[3].usable_bottom == first_addr);
  CHECK(reused);
  for (auto& s : again) {
    pool.release(std::move(s));
  }

  // a custom 1 MiB stack runs a 512 KiB C frame, then is unmapped (not cached)
  {
    struct Result {
      std::int32_t checksum = 0;
    };
    Result result{};
    const std::int32_t expected = dojio_c_test_big_frame_512k(777);
    ctx::SwitchState main_state{};
    ctx::PooledStack big = pool.acquire(1024 * 1024);
    CHECK(big.usable_size >= 1024 * 1024);
    struct BigWorker {
      ctx::PooledStack stack{};
      ctx::SwitchState sw{};
      ctx::Context ctx{};
      ctx::SwitchState* caller_state = nullptr;
      std::int32_t checksum = 0;
    };
    struct BigEntry {
      static void run(ctx::Transfer incoming) noexcept {
        auto* self = static_cast<BigWorker*>(incoming.data);
        self->ctx = incoming.from;
        ctx::enter_new_context(*self->caller_state);
        self->checksum = dojio_c_test_big_frame_512k(777);
        ctx::switch_context_final(*self->caller_state, self->ctx, self);
      }
    };
    BigWorker worker{};
    worker.stack = std::move(big);
    worker.sw.bounds = ctx::StackBounds{worker.stack.usable_bottom, worker.stack.usable_size};
    worker.caller_state = &main_state;
    worker.ctx = dojio_make_context(worker.stack.usable_top, worker.stack.usable_size, &BigEntry::run);
    static_cast<void>(ctx::switch_context(main_state, worker.sw, worker.ctx, &worker));
    CHECK(worker.checksum == expected);
    result.checksum = worker.checksum;
    pool.release(std::move(worker.stack));
    // custom-sized stacks are not cached
    CHECK(pool.cached_count() == 4); // only the 4 default-sized ones from above
  }

  // change the default stack size: subsequent acquire() returns the new size
  pool.set_default_stack_size(64 * 1024);
  CHECK(pool.stack_size() == 64 * 1024);
  ctx::PooledStack small = pool.acquire();
  CHECK(small.usable_size == 64 * 1024);
  pool.release(std::move(small));
  CHECK(pool.cached_count() == 1);

  pool.clear();
  CHECK(pool.cached_count() == 0);
}
