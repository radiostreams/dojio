#include <doctest/doctest.h>

#include <cstdint>
#include <iterator>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include <dojio/generator.hpp>

namespace {

struct Emit {
  std::int32_t value = 0;
  using result_type = void;
};

struct Query {
  std::int32_t value = 0;
  using result_type = std::int32_t;
};

/// RAII guard counting destructor runs (to verify early-stop unwinds).
struct ScopeGuard {
  std::int32_t& counter;
  ~ScopeGuard() { counter += 1; }
};

} // namespace

TEST_CASE("Generator: lazy begin, captures emissions in order, single pass") {
  bool started = false;
  std::vector<std::int32_t> values;
  auto gen = dojio::effio::Generator<Emit>([&] {
    started = true;
    for (std::int32_t i = 0; i < 4; i += 1) {
      dojio::effio::perform(Emit{i});
    }
  });
  CHECK_FALSE(started);

  for (const Emit& effect : gen) {
    values.push_back(effect.value);
  }
  CHECK(started);
  CHECK(values == std::vector<std::int32_t>({0, 1, 2, 3}));
}

TEST_CASE("Generator: empty action produces an empty range and cannot restart") {
  auto gen = dojio::effio::Generator<Emit>([] {});
  auto it = gen.begin();
  CHECK(it == std::default_sentinel);
  CHECK_THROWS_AS(static_cast<void>(gen.begin()), std::logic_error);
}

TEST_CASE("Generator: other effects delegate to the enclosing handler stack") {
  std::vector<std::int32_t> queried;
  std::vector<std::int32_t> captured;
  std::int32_t after_loop = 0;

  dojio::effio::deep::try_with(
      [&] {
        auto gen = dojio::effio::Generator<Emit>([&] {
          const std::int32_t answer = dojio::effio::perform(Query{1});
          dojio::effio::perform(Emit{answer});
          dojio::effio::perform(Emit{answer + 1});
        });
        for (const Emit& effect : gen) {
          captured.push_back(effect.value);
        }
        after_loop = 1;
      },
      dojio::effio::handlers(dojio::effio::on<Query>([&](Query query, auto& k) {
        queried.push_back(query.value);
        return std::move(k).resume(query.value * 10);
      })));

  CHECK(queried == std::vector<std::int32_t>({1}));
  CHECK(captured == std::vector<std::int32_t>({10, 11}));
  CHECK(after_loop == 1);
}

TEST_CASE("Generator: early break unwinds the suspended action only on destruction") {
  std::int32_t guards = 0;
  {
    auto gen = dojio::effio::Generator<Emit>([&] {
      ScopeGuard guard{guards};
      for (std::int32_t i = 0; i < 100; i += 1) {
        dojio::effio::perform(Emit{i});
      }
    });
    std::int32_t count = 0;
    for (const Emit& effect : gen) {
      static_cast<void>(effect);
      count += 1;
      if (count == 3) {
        break;
      }
    }
    CHECK(count == 3);
    CHECK(guards == 0); // action is still suspended at the third emission
  }
  CHECK(guards == 1);
}

TEST_CASE("Generator: exception thrown by the action propagates and unwinds once") {
  std::int32_t guards = 0;
  auto gen = dojio::effio::Generator<Emit>([&] {
    ScopeGuard guard{guards};
    dojio::effio::perform(Emit{1});
    throw std::runtime_error("generator action failed");
  });

  auto it = gen.begin();
  REQUIRE(it != std::default_sentinel);
  CHECK(it->value == 1);
  CHECK_THROWS_AS(it.operator++(), std::runtime_error);
  CHECK(guards == 1);
  CHECK(it == std::default_sentinel);
}

TEST_CASE("Generator: single-pass and precondition enforcement") {
  using Gen = dojio::effio::Generator<Emit>;
  static_assert(!std::is_copy_constructible_v<Gen>);
  static_assert(!std::is_copy_constructible_v<Gen::iterator>);
  static_assert(std::is_move_constructible_v<Gen>);
  static_assert(std::is_move_constructible_v<Gen::iterator>);

  auto gen = dojio::effio::Generator<Emit>([] {
    dojio::effio::perform(Emit{1});
    dojio::effio::perform(Emit{2});
  });
  auto it = gen.begin();
  REQUIRE(it != std::default_sentinel);
  CHECK(it->value == 1);

  // second begin() is a multi-pass/restart attempt
  CHECK_THROWS_AS(static_cast<void>(gen.begin()), std::logic_error);

  it.operator++();
  REQUIRE(it != std::default_sentinel);
  CHECK(it->value == 2);
  it.operator++();
  CHECK(it == std::default_sentinel);

  // dead iterator operations and restart after completion are contract violations
  CHECK_THROWS_AS(it.operator++(), std::logic_error);
  CHECK_THROWS_AS(static_cast<void>(*it), std::logic_error);
  CHECK_THROWS_AS(static_cast<void>(gen.begin()), std::logic_error);
}

TEST_CASE("Generator: recursive depth-first emissions and high emission count") {
  std::vector<std::int32_t> got;
  auto recursive = dojio::effio::Generator<Emit>([&] {
    auto visit = [&](auto&& self, std::int32_t n) -> void {
      if (n <= 0) {
        return;
      }
      dojio::effio::perform(Emit{n});
      self(self, n - 1);
      self(self, n - 1);
    };
    visit(visit, 3);
  });
  for (const Emit& effect : recursive) {
    got.push_back(effect.value);
  }
  CHECK(got == std::vector<std::int32_t>({3, 2, 1, 1, 2, 1, 1}));

  std::int32_t count = 0;
  auto many = dojio::effio::Generator<Emit>([&] {
    for (std::int32_t i = 0; i < 4000; i += 1) {
      dojio::effio::perform(Emit{i});
    }
  });
  for (const Emit& effect : many) {
    static_cast<void>(effect);
    count += 1;
  }
  CHECK(count == 4000);
}

TEST_CASE("Generator: moving the generator before begin keeps the action usable") {
  auto gen = dojio::effio::Generator<Emit>([] { dojio::effio::perform(Emit{7}); });
  auto moved = std::move(gen);

  std::vector<std::int32_t> got;
  for (const Emit& effect : moved) {
    got.push_back(effect.value);
  }
  CHECK(got == std::vector<std::int32_t>({7}));
}

static_assert(std::input_iterator<dojio::effio::Generator<Emit>::iterator>);

TEST_CASE("Generator iterator post-increment advances properly") {
  auto gen = dojio::effio::Generator<Emit>([] {
    dojio::effio::perform(Emit{10});
    dojio::effio::perform(Emit{20});
  });
  auto it = gen.begin();
  REQUIRE(it != gen.end());
  CHECK(it->value == 10);
  it++;
  REQUIRE(it != gen.end());
  CHECK(it->value == 20);
  it++;
  CHECK(it == gen.end());
}
