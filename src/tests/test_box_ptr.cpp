#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <stdexcept>
#include <utility>

#include <dojio/dojio_memory.hpp>

namespace {

/// Counts allocation / deallocation on a backing resource, to check that the
/// allocator stored in the box is the one actually used.
class CountingResource final : public std::pmr::memory_resource {
public:
  explicit CountingResource(std::pmr::memory_resource* upstream = std::pmr::new_delete_resource())
      : upstream_(upstream) {}

  std::uint64_t allocations = 0;
  std::uint64_t deallocations = 0;
  std::size_t last_deallocation_size = 0;
  void* last_allocation_ptr = nullptr;
  void* last_deallocation_ptr = nullptr;

private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    ++allocations;
    last_allocation_ptr = upstream_->allocate(bytes, alignment);
    return last_allocation_ptr;
  }

  void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
    ++deallocations;
    last_deallocation_size = bytes;
    last_deallocation_ptr = p;
    upstream_->deallocate(p, bytes, alignment);
  }

  [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }

  std::pmr::memory_resource* upstream_;
};

/// Counts live instances and records the constructor arguments it received.
struct Widget {
  static inline std::int32_t alive = 0;

  Widget(std::int32_t a, std::int32_t b) : sum(a + b) { ++alive; }
  explicit Widget(std::int32_t a) : sum(a) { ++alive; }
  ~Widget() { --alive; }

  [[nodiscard]] std::int32_t doubled() const { return sum * 2; }

  std::int32_t sum;
};

} // namespace

TEST_CASE("BoxPtr default initializes to an empty box") {
  dojio::BoxPtr<Widget> box;
  CHECK_FALSE(static_cast<bool>(box));
  CHECK(box.get() == nullptr);
}

TEST_CASE("BoxPtr::make allocates and forwards the arguments to the constructor") {
  CountingResource resource;
  std::pmr::polymorphic_allocator<Widget> allocator{&resource};

  CHECK(Widget::alive == 0);
  {
    auto box = dojio::BoxPtr<Widget>::make_with_allocator(allocator, 20, 22);

    CHECK(static_cast<bool>(box));
    CHECK(box.get() != nullptr);
    CHECK(Widget::alive == 1);
    CHECK(box->sum == 42);
    CHECK(box->doubled() == 84);
    CHECK((*box).sum == 42);

    CHECK(resource.allocations == 1);
    CHECK(resource.deallocations == 0);
  }
  CHECK(Widget::alive == 0);
  CHECK(resource.allocations == 1);
  CHECK(resource.deallocations == 1);
}

TEST_CASE("BoxPtr stores and exposes the allocator it was built with") {
  CountingResource resource;
  std::pmr::polymorphic_allocator<Widget> allocator{&resource};

  auto box = dojio::BoxPtr<Widget>::make_with_allocator(allocator, 7);
  CHECK(box.get_allocator().resource() == &resource);
}

TEST_CASE("BoxPtr move construction transfers ownership") {
  std::pmr::polymorphic_allocator<Widget> allocator{std::pmr::new_delete_resource()};

  auto source = dojio::BoxPtr<Widget>::make_with_allocator(allocator, 5);
  Widget* raw = source.get();

  dojio::BoxPtr<Widget> destination{std::move(source)};
  CHECK_FALSE(static_cast<bool>(source));
  CHECK(destination.get() == raw);
  CHECK(destination->sum == 5);
  CHECK(Widget::alive == 1);
}

TEST_CASE("BoxPtr move assignment destroys the previous object") {
  std::pmr::polymorphic_allocator<Widget> allocator{std::pmr::new_delete_resource()};

  auto first = dojio::BoxPtr<Widget>::make_with_allocator(allocator, 1);
  Widget* first_raw = first.get();
  auto second = dojio::BoxPtr<Widget>::make_with_allocator(allocator, 2);
  Widget* second_raw = second.get();

  CHECK(Widget::alive == 2);
  first = std::move(second);
  CHECK(Widget::alive == 1);
  CHECK_FALSE(static_cast<bool>(second));
  CHECK(first.get() == second_raw);
  CHECK(first.get() != first_raw);
  CHECK(first->sum == 2);
}

TEST_CASE("BoxPtr reset destroys and deallocates the object") {
  CountingResource resource;
  std::pmr::polymorphic_allocator<Widget> allocator{&resource};

  auto box = dojio::BoxPtr<Widget>::make_with_allocator(allocator, 3);
  CHECK(Widget::alive == 1);

  box.reset();
  CHECK_FALSE(static_cast<bool>(box));
  CHECK(box.get() == nullptr);
  CHECK(Widget::alive == 0);
  CHECK(resource.deallocations == 1);

  // reset on an empty box is a no-op
  box.reset();
  CHECK(resource.deallocations == 1);
}

TEST_CASE("BoxPtr::make returns the storage when the constructor throws") {
  struct Throwing {
    explicit Throwing(bool fail) {
      if (fail) {
        throw std::runtime_error{"boom"};
      }
    }
  };

  CountingResource resource;
  std::pmr::polymorphic_allocator<Throwing> allocator{&resource};

  CHECK_THROWS_AS(dojio::BoxPtr<Throwing>::make_with_allocator(allocator, true), std::runtime_error);
  CHECK(resource.allocations == 1);
  CHECK(resource.deallocations == 1);
}

namespace {
// A default-constructible type exercising the empty-argument make overload.
struct Empty {};
} // namespace

TEST_CASE("BoxPtr::make works without constructor arguments") {
  std::pmr::polymorphic_allocator<Empty> allocator{std::pmr::new_delete_resource()};
  auto box = dojio::BoxPtr<Empty>::make_with_allocator(allocator);
  CHECK(static_cast<bool>(box));
  CHECK(box.get() != nullptr);
}

namespace {
struct Base {
  virtual ~Base() = default;
  explicit Base(std::int32_t v) : value(v) {}
  std::int32_t value = 0;
};

struct Derived final : Base {
  explicit Derived(std::int32_t v) : Base(v) {}
  std::uint64_t payload[8]{};
};
} // namespace

TEST_CASE("BoxPtr converting move construction deallocates the concrete object size") {
  CountingResource resource;
  std::pmr::polymorphic_allocator<Derived> allocator{&resource};

  CHECK(sizeof(Derived) > sizeof(Base));
  {
    auto derived = dojio::BoxPtr<Derived>::make_with_allocator(allocator, 42);
    Derived* raw = derived.get();

    dojio::BoxPtr<Base> base{std::move(derived)};
    CHECK_FALSE(static_cast<bool>(derived));
    CHECK(base.get() == static_cast<Base*>(raw));
    CHECK(base->value == 42);
    CHECK(resource.allocations == 1);
  }
  CHECK(resource.deallocations == 1);
  // the storage is returned with the size of the derived object, not the base
  CHECK(resource.last_deallocation_size == sizeof(Derived));
}

TEST_CASE("BoxPtr converting move assignment deallocates the previous and concrete object sizes") {
  CountingResource resource;
  std::pmr::polymorphic_allocator<Derived> derived_allocator{&resource};
  std::pmr::polymorphic_allocator<Base> base_allocator{&resource};

  auto base = dojio::BoxPtr<Base>::make_with_allocator(base_allocator, 1);
  auto derived = dojio::BoxPtr<Derived>::make_with_allocator(derived_allocator, 2);
  Derived* raw = derived.get();

  base = std::move(derived);
  CHECK_FALSE(static_cast<bool>(derived));
  CHECK(base.get() == static_cast<Base*>(raw));
  CHECK(base->value == 2);
  // the previous Base was deallocated with sizeof(Base)
  CHECK(resource.deallocations == 1);
  CHECK(resource.last_deallocation_size == sizeof(Base));

  base.reset();
  CHECK(resource.deallocations == 2);
  CHECK(resource.last_deallocation_size == sizeof(Derived));
}

namespace {

// Bases without a virtual destructor: converting to them must not compile.
struct NonVirtualBase {
  std::int32_t v = 0;
};
struct NonVirtualDerived : NonVirtualBase {};

// Multiple inheritance: the second base subobject does not sit at offset 0, so the
// derived-to-second-base conversion adjusts the pointer.
struct PolyBase1 {
  virtual ~PolyBase1() = default;
  std::int32_t a = 0;
};
struct PolyBase2 {
  virtual ~PolyBase2() = default;
  std::int32_t b = 0;
};
struct MultiDerived final : PolyBase1, PolyBase2 {
  std::uint64_t payload[4]{};
};

} // namespace

// a conversion to a base without a virtual destructor must not be available
static_assert(!std::is_convertible_v<dojio::BoxPtr<NonVirtualDerived>, dojio::BoxPtr<NonVirtualBase>>);

TEST_CASE("BoxPtr multiple-inheritance conversion deallocates the original allocation address and size") {
  CountingResource resource;
  std::pmr::polymorphic_allocator<MultiDerived> allocator{&resource};
  {
    auto derived = dojio::BoxPtr<MultiDerived>::make_with_allocator(allocator);
    MultiDerived* raw = derived.get();
    void* allocation = resource.last_allocation_ptr;
    REQUIRE(allocation == static_cast<void*>(raw));

    dojio::BoxPtr<PolyBase2> second{std::move(derived)};
    CHECK_FALSE(static_cast<bool>(derived));
    // the second base is reached through pointer adjustment: the stored pointer
    // differs from the original allocation address
    CHECK(static_cast<void*>(second.get()) == static_cast<void*>(static_cast<PolyBase2*>(raw)));
    CHECK(static_cast<void*>(second.get()) != allocation);
    CHECK(resource.deallocations == 0);
  }
  // the deallocation used the ORIGINAL allocation address and the derived size,
  // not the adjusted base pointer
  CHECK(resource.deallocations == 1);
  CHECK(resource.last_deallocation_ptr == resource.last_allocation_ptr);
  CHECK(resource.last_deallocation_size == sizeof(MultiDerived));
}

TEST_CASE("BoxPtr self-referential move assignment destroys old node after stealing child") {
  struct Node {
    std::int32_t id = 0;
    dojio::BoxPtr<Node> next;
  };
  CountingResource resource;
  std::pmr::polymorphic_allocator<Node> alloc{&resource};

  auto head = dojio::BoxPtr<Node>::make_with_allocator(alloc);
  head->id = 1;
  head->next = dojio::BoxPtr<Node>::make_with_allocator(alloc);
  head->next->id = 2;

  head = std::move(head->next);
  REQUIRE(static_cast<bool>(head));
  CHECK(head->id == 2);
  CHECK_FALSE(static_cast<bool>(head->next));
  CHECK(resource.deallocations == 1);

  head.reset();
  CHECK(resource.deallocations == 2);
}
