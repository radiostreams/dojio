#include <doctest/doctest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <mutex>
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

/// Move-only type recording its move constructions, to check that make() can move an
/// already constructed value into the allocation.
struct Movable {
  static inline std::atomic<std::int32_t> moves{0};

  explicit Movable(std::int32_t a) : sum(a) {}
  Movable(Movable&& other) noexcept : sum(other.sum) {
    other.sum = -1; // mark the source as moved-from
    moves.fetch_add(1);
  }
  Movable(const Movable&) = delete;
  Movable& operator=(const Movable&) = delete;
  Movable& operator=(Movable&&) = delete;

  std::int32_t sum;
};

/// Value type demonstrating the recommended pattern: since AtomicSharedValue no longer
/// owns a mutex, the synchronization lives in the value itself.
struct LockedCounter {
  std::mutex mutex;
  std::int64_t value = 0;
};

using Handle = dojio::AtomicSharedValue<Widget>;
using MovableHandle = dojio::AtomicSharedValue<Movable>;

static_assert(std::is_copy_constructible_v<Handle>);
static_assert(std::is_copy_assignable_v<Handle>);
static_assert(std::is_move_constructible_v<Handle>);
static_assert(std::is_move_assignable_v<Handle>);
// the handle is pointer-like: operator* gives a mutable reference and operator-> a
// pointer, even on a const handle (as std::shared_ptr does)
static_assert(std::is_same_v<decltype(*std::declval<Handle&>()), Widget&>);
static_assert(std::is_same_v<decltype(std::declval<Handle&>().operator->()), Widget*>);
static_assert(std::is_same_v<decltype(*std::declval<const Handle&>()), Widget&>);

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
    // the reference count, the resource and the value live in one allocation
    CHECK(resource.allocations == 1);
    CHECK(resource.deallocations == 0);

    CHECK(handle->sum == 42);
    CHECK(handle->doubled() == 84);
    CHECK((*handle).sum == 42);
    handle->sum = 7;
    CHECK(handle->sum == 7);
  }
  CHECK(Widget::alive.load() == 0);
  CHECK(resource.allocations == 1);
  CHECK(resource.deallocations == 1);
}

TEST_CASE("make moves an existing value into the allocation") {
  CountingResource resource;
  const std::int32_t moves_before = Movable::moves.load();

  Movable source{42};
  auto handle = MovableHandle::make_with_allocator(&resource, std::move(source));

  // the value was move constructed inside the single allocation
  CHECK(Movable::moves.load() == moves_before + 1);
  CHECK(source.sum == -1);
  CHECK(handle->sum == 42);
  CHECK(handle.use_count() == 1);
  CHECK(handle.resource() == &resource);
  CHECK(resource.allocations == 1);
}

TEST_CASE("make moves an existing value with the default resource") {
  Movable source{7};
  auto handle = MovableHandle::make(std::move(source));

  CHECK(source.sum == -1);
  CHECK(handle->sum == 7);
  CHECK(handle.resource() == std::pmr::new_delete_resource());
}

TEST_CASE("make accepts a braced initializer list") {
  auto handle = dojio::AtomicSharedValue<std::vector<std::int32_t>>::make({1, 2, 3});

  CHECK(handle->size() == 3U);
  CHECK((*handle)[2] == 3);
  CHECK(handle.resource() == std::pmr::new_delete_resource());
}

TEST_CASE("operator* and operator-> give access to the shared value") {
  auto handle = Handle::make(5);
  CHECK(handle->sum == 5);
  CHECK((*handle).sum == 5);
  handle->sum = 6;

  // the handle is pointer-like: a const handle still gives mutable access to the
  // shared value (as std::shared_ptr does)
  const Handle& const_handle = handle;
  CHECK(const_handle->sum == 6);
  const_handle->sum = 8;
  CHECK(handle->sum == 8);
}

TEST_CASE("copy shares the value, the last reference destroys it") {
  auto handle = Handle::make(7);
  CHECK(handle.use_count() == 1);
  {
    Handle shared = handle;
    CHECK(shared.use_count() == 2);
    CHECK(handle.use_count() == 2);
    CHECK(shared->sum == 7);

    Handle assigned;
    assigned = handle;
    CHECK(assigned.use_count() == 3);

    handle = Handle{}; // drop the reference
    CHECK(handle.empty());
    CHECK(Widget::alive.load() == 1);
    CHECK(shared->sum == 7);
  }
  CHECK(Widget::alive.load() == 0);
}

TEST_CASE("move transfers the reference without touching the count") {
  auto source = Handle::make(11);
  CHECK(source.use_count() == 1);

  Handle destination{std::move(source)};
  CHECK(source.empty());
  CHECK(destination.use_count() == 1);
  CHECK(destination->sum == 11);
  CHECK(Widget::alive.load() == 1);

  Handle assigned;
  assigned = std::move(destination);
  CHECK(destination.empty());
  CHECK(assigned.use_count() == 1);
  CHECK(assigned->sum == 11);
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

TEST_CASE("concurrent writers serialize on the mutex owned by the value") {
  auto handle = dojio::AtomicSharedValue<LockedCounter>::make();

  constexpr std::int64_t k_threads = 8;
  constexpr std::int64_t k_iterations = 20000;
  std::vector<std::thread> threads;
  threads.reserve(k_threads);
  for (std::int64_t index = 0; index < k_threads; ++index) {
    threads.emplace_back([&handle] {
      for (std::int64_t iteration = 0; iteration < k_iterations; ++iteration) {
        LockedCounter& counter = *handle;
        std::lock_guard<std::mutex> lock{counter.mutex};
        counter.value += 1;
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  LockedCounter& counter = *handle;
  std::lock_guard<std::mutex> lock{counter.mutex};
  CHECK(counter.value == k_threads * k_iterations);
}

TEST_CASE("readers and writers can access the same value concurrently") {
  auto handle = dojio::AtomicSharedValue<LockedCounter>::make();

  constexpr std::int64_t k_writers = 4;
  constexpr std::int64_t k_readers = 4;
  constexpr std::int64_t k_iterations = 20000;
  std::atomic<std::int32_t> errors{0};
  std::vector<std::thread> threads;
  for (std::int64_t index = 0; index < k_writers; ++index) {
    threads.emplace_back([&handle] {
      for (std::int64_t iteration = 0; iteration < k_iterations; ++iteration) {
        LockedCounter& counter = *handle;
        std::lock_guard<std::mutex> lock{counter.mutex};
        counter.value += 1;
      }
    });
  }
  for (std::int64_t index = 0; index < k_readers; ++index) {
    threads.emplace_back([&handle, &errors] {
      std::int64_t previous = 0;
      for (std::int64_t iteration = 0; iteration < k_iterations; ++iteration) {
        LockedCounter& counter = *handle;
        std::lock_guard<std::mutex> lock{counter.mutex};
        // the value only grows: a reader never observes it going backward
        if (counter.value < previous) {
          errors.fetch_add(1);
        }
        previous = counter.value;
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(errors.load() == 0);
  LockedCounter& counter = *handle;
  std::lock_guard<std::mutex> lock{counter.mutex};
  CHECK(counter.value == k_writers * k_iterations);
}

TEST_CASE("AtomicSharedValue self-referential copy and move assignment stay memory safe") {
  struct Node {
    std::int32_t id = 0;
    dojio::AtomicSharedValue<Node> next;
  };
  CountingResource resource;

  auto head = dojio::AtomicSharedValue<Node>::make_with_allocator(&resource);
  head->id = 1;
  head->next = dojio::AtomicSharedValue<Node>::make_with_allocator(&resource);
  head->next->id = 2;
  head->next->next = dojio::AtomicSharedValue<Node>::make_with_allocator(&resource);
  head->next->next->id = 3;

  head = head->next;
  REQUIRE(static_cast<bool>(head));
  CHECK(head->id == 2);
  CHECK(resource.deallocations == 1);

  head = std::move(head->next);
  REQUIRE(static_cast<bool>(head));
  CHECK(head->id == 3);
  CHECK(resource.deallocations == 2);

  head = dojio::AtomicSharedValue<Node>{};
  CHECK(resource.deallocations == 3);
}
