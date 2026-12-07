#include <doctest/doctest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <dojio/atomic_shared_value.hpp>

namespace {

/// Counts allocation / deallocation on a backing resource, to check that the single
/// allocation of an AtomicSharedValue is returned exactly once.
class CountingResource final : public std::pmr::memory_resource {
public:
  explicit CountingResource(std::pmr::memory_resource* upstream = std::pmr::new_delete_resource())
      : upstream_(upstream) {}

  std::uint64_t allocations = 0;
  std::uint64_t deallocations = 0;

private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    allocations += 1;
    return upstream_->allocate(bytes, alignment);
  }

  void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
    deallocations += 1;
    upstream_->deallocate(p, bytes, alignment);
  }

  [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }

  std::pmr::memory_resource* upstream_;
};

/// Counts live instances and records the constructor arguments it received.
struct Widget {
  static inline std::atomic<std::int32_t> alive{0};

  Widget(std::int32_t a, std::int32_t b) : sum(a + b) { alive.fetch_add(1); }
  explicit Widget(std::int32_t a) : sum(a) { alive.fetch_add(1); }
  Widget(const Widget&) = delete;
  Widget& operator=(const Widget&) = delete;
  ~Widget() { alive.fetch_sub(1); }

  [[nodiscard]] std::int32_t doubled() const { return sum * 2; }

  std::int32_t sum;
};

using Handle = dojio::AtomicSharedValue<Widget>;

static_assert(std::is_copy_constructible_v<Handle>);
static_assert(std::is_copy_assignable_v<Handle>);
static_assert(std::is_move_constructible_v<Handle>);
static_assert(std::is_move_assignable_v<Handle>);
// the guard is a movable RAII lock, never copyable
static_assert(!std::is_copy_constructible_v<Handle::Guard>);
static_assert(std::is_move_constructible_v<Handle::Guard>);
// the value is not dereferenced through the handle: no pointer-like operators
template <typename U, typename = void> struct HasDereference : std::false_type {};
template <typename U> struct HasDereference<U, std::void_t<decltype(*std::declval<U&>())>> : std::true_type {};
template <typename U, typename = void> struct HasArrow : std::false_type {};
template <typename U> struct HasArrow<U, std::void_t<decltype(std::declval<U&>().operator->())>> : std::true_type {};
static_assert(!HasDereference<Handle>::value);
static_assert(!HasArrow<Handle>::value);

} // namespace

TEST_CASE("default initialization is an empty handle") {
  Handle handle;
  CHECK(handle.empty());
  CHECK_FALSE(static_cast<bool>(handle));
  CHECK(handle.use_count() == 0);
  CHECK(handle.resource() == nullptr);
}

TEST_CASE("make allocates a single region from the resource and forwards the arguments") {
  CountingResource resource;

  CHECK(Widget::alive.load() == 0);
  {
    auto handle = Handle::make_with_allocator(&resource, 20, 22);

    CHECK_FALSE(handle.empty());
    CHECK(static_cast<bool>(handle));
    CHECK(Widget::alive.load() == 1);
    CHECK(handle.use_count() == 1);
    CHECK(handle.resource() == &resource);
    // the reference count, the mutex, the resource and the value live in one allocation
    CHECK(resource.allocations == 1);
    CHECK(resource.deallocations == 0);

    {
      auto guard = handle.guard();
      CHECK(guard.get().sum == 42);
      CHECK(guard->doubled() == 84);
      CHECK((*guard).sum == 42);
    }
    {
      auto guard = handle.guard();
      guard.get().sum = 7;
    }
    {
      auto guard = handle.guard();
      CHECK(guard.get().sum == 7);
    }
  }
  CHECK(Widget::alive.load() == 0);
  CHECK(resource.allocations == 1);
  CHECK(resource.deallocations == 1);
}

TEST_CASE("guard serializes the accesses to the value") {
  auto handle = Handle::make(3);

  {
    auto writer = handle.guard();
    writer.get().sum = 1;
    // the lock is held until the guard is destroyed, so only check that the guard
    // sees its own write here
    CHECK(writer->sum == 1);
  }
  {
    auto guard = handle.guard();
    CHECK(guard.get().sum == 1);
  }
}

TEST_CASE("unprotected returns a raw reference") {
  auto handle = Handle::make(5);
  CHECK(handle.unprotected().sum == 5);
  handle.unprotected().sum = 6;

  // the handle is pointer-like: a const handle still gives mutable access to the
  // shared value (as std::shared_ptr does)
  const Handle& const_handle = handle;
  CHECK(const_handle.unprotected().sum == 6);
  const_handle.unprotected().sum = 8;
  CHECK(handle.unprotected().sum == 8);
}

TEST_CASE("copy shares the value, the last reference destroys it") {
  auto handle = Handle::make(7);
  CHECK(handle.use_count() == 1);
  {
    Handle shared = handle;
    CHECK(shared.use_count() == 2);
    CHECK(handle.use_count() == 2);
    {
      auto guard = shared.guard();
      CHECK(guard.get().sum == 7);
    }

    Handle assigned;
    assigned = handle;
    CHECK(assigned.use_count() == 3);

    handle = Handle{}; // drop the reference
    CHECK(handle.empty());
    CHECK(Widget::alive.load() == 1);
    CHECK(shared.guard().get().sum == 7);
  }
  CHECK(Widget::alive.load() == 0);
}

TEST_CASE("move transfers the reference without touching the count") {
  auto source = Handle::make(11);
  CHECK(source.use_count() == 1);

  Handle destination{std::move(source)};
  CHECK(source.empty());
  CHECK(destination.use_count() == 1);
  CHECK(destination.guard().get().sum == 11);
  CHECK(Widget::alive.load() == 1);

  Handle assigned;
  assigned = std::move(destination);
  CHECK(destination.empty());
  CHECK(assigned.use_count() == 1);
  CHECK(assigned.guard().get().sum == 11);
}

TEST_CASE("moving a guard empties the source guard") {
  auto handle = Handle::make(3);

  {
    auto source = handle.guard();
    CHECK(static_cast<bool>(source));
    Handle::Guard destination{std::move(source)};
    CHECK_FALSE(static_cast<bool>(source));
    CHECK(source.operator->() == nullptr);
    CHECK(static_cast<bool>(destination));
    destination.get().sum = 9;
  }
  CHECK(handle.guard().get().sum == 9);

  {
    auto source = handle.guard();
    Handle::Guard destination;
    destination = std::move(source);
    CHECK_FALSE(static_cast<bool>(source));
    CHECK(source.operator->() == nullptr);
    CHECK(static_cast<bool>(destination));
  }

  {
    const Handle& const_handle = handle;
    auto source = const_handle.guard();
    CHECK(static_cast<bool>(source));
    Handle::Guard destination{std::move(source)};
    CHECK_FALSE(static_cast<bool>(source));
    CHECK(source.operator->() == nullptr);
    CHECK(destination.get().sum == 9);
  }
}

TEST_CASE("make returns the storage when the constructor throws") {
  struct Throwing {
    explicit Throwing(bool fail) {
      if (fail) {
        throw std::runtime_error{"boom"};
      }
    }
  };

  CountingResource resource;

  CHECK_THROWS_AS(dojio::AtomicSharedValue<Throwing>::make_with_allocator(&resource, true), std::runtime_error);
  CHECK(resource.allocations == 1);
  CHECK(resource.deallocations == 1);
}

TEST_CASE("the atomic reference count is safe under concurrent copies and resets") {
  auto handle = Handle::make(1);

  constexpr std::int32_t k_threads = 8;
  constexpr std::int32_t k_iterations = 20000;
  std::atomic<std::int32_t> errors{0};
  std::vector<std::thread> threads;
  threads.reserve(k_threads);
  for (std::int32_t index = 0; index < k_threads; ++index) {
    threads.emplace_back([&handle, &errors] {
      for (std::int32_t iteration = 0; iteration < k_iterations; ++iteration) {
        Handle copy = handle;
        if (copy.use_count() < 2) {
          errors.fetch_add(1);
        }
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(errors.load() == 0);
  CHECK(handle.use_count() == 1);
  CHECK(Widget::alive.load() == 1);
}

TEST_CASE("the reader / writer lock serializes the accesses of concurrent writers") {
  auto handle = dojio::AtomicSharedValue<std::int64_t>::make(0);

  constexpr std::int64_t k_threads = 8;
  constexpr std::int64_t k_iterations = 20000;
  std::vector<std::thread> threads;
  threads.reserve(k_threads);
  for (std::int64_t index = 0; index < k_threads; ++index) {
    threads.emplace_back([&handle] {
      for (std::int64_t iteration = 0; iteration < k_iterations; ++iteration) {
        auto guard = handle.guard();
        guard.get() += 1;
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(handle.guard().get() == k_threads * k_iterations);
}

TEST_CASE("readers and writers can access the same value concurrently") {
  auto handle = dojio::AtomicSharedValue<std::int64_t>::make(0);

  constexpr std::int64_t k_writers = 4;
  constexpr std::int64_t k_readers = 4;
  constexpr std::int64_t k_iterations = 20000;
  std::atomic<std::int32_t> errors{0};
  std::vector<std::thread> threads;
  for (std::int64_t index = 0; index < k_writers; ++index) {
    threads.emplace_back([&handle] {
      for (std::int64_t iteration = 0; iteration < k_iterations; ++iteration) {
        auto guard = handle.guard();
        guard.get() += 1;
      }
    });
  }
  for (std::int64_t index = 0; index < k_readers; ++index) {
    threads.emplace_back([&handle, &errors] {
      std::int64_t previous = 0;
      for (std::int64_t iteration = 0; iteration < k_iterations; ++iteration) {
        auto guard = handle.guard();
        // the value only grows: a reader never observes it going backward
        if (guard.get() < previous) {
          errors.fetch_add(1);
        }
        previous = guard.get();
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(errors.load() == 0);
  CHECK(handle.guard().get() == k_writers * k_iterations);
}
