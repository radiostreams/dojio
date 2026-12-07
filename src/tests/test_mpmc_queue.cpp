#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <dojio/mpmc_queue.hpp>

namespace {

using EnqueueResult = tl::expected<void, dojio::QueueError>;
using ItemResult = tl::expected<std::uint64_t, dojio::QueueError>;
using TryItemResult = tl::expected<std::optional<std::uint64_t>, dojio::QueueError>;

/// Creates the queue ends and returns them once, caller-owned.
struct QueueEnds {
  dojio::MpmcSender<std::uint64_t> sender;
  dojio::MpmcReceiver<std::uint64_t> receiver;
};

QueueEnds make_queue(std::uint64_t max_items) {
  auto ends = dojio::make_mpmc_queue<std::uint64_t>(dojio::MpmcQueueOptions{.max_items = max_items});
  return QueueEnds{ends.first, ends.second};
}

/// Polls the engine until the predicate holds or the timeout expires; returns whether
/// the predicate eventually held.
template <typename Predicate>
bool poll_until(dojio::RingEngine& engine, Predicate done, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    engine.poll(std::uint64_t{16});
    if (!done()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  return done();
}

/// Creates an engine for the continuation tests.
std::unique_ptr<dojio::RingEngine> make_engine() {
  auto result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(result.has_value());
  return std::move(result).value();
}

/// Pops the next item, expecting it to be present.
std::uint64_t require_pop(dojio::MpmcReceiver<std::uint64_t>& receiver) {
  TryItemResult result = receiver.try_dequeue();
  REQUIRE(result.has_value());
  REQUIRE(result->has_value());
  return **result;
}

/// Re-arming ring producer used by the stress test: enqueues 0..total-1 through
/// enqueue_with_continuation and closes the queue when done.
struct RingProducer {
  dojio::MpmcSender<std::uint64_t> sender;
  dojio::RingEngine* engine = nullptr;
  std::uint64_t total = 0;
  std::uint64_t next = 0;
  bool inline_call = false;
  bool failed = false;

  void drive() {
    while (next < total) {
      inline_call = true;
      const dojio::OperationId id =
          sender.enqueue_with_continuation(*engine, next, [this](dojio::RingEngine&, EnqueueResult result) {
            if (!result.has_value()) {
              failed = true;
              return;
            }
            next += 1;
            if (!inline_call) {
              drive();
            }
          });
      inline_call = false;
      if (failed || id != dojio::k_invalid_operation_id) {
        return;
      }
    }
    sender.close();
  }
};

} // namespace

TEST_CASE("make_mpmc_queue builds a FIFO queue") {
  QueueEnds ends = make_queue(8);
  CHECK_FALSE(ends.sender.closed());
  CHECK_FALSE(ends.receiver.closed());

  auto first = ends.sender.try_enqueue(std::uint64_t{1});
  REQUIRE(first.has_value());
  CHECK(*first);
  auto second = ends.sender.try_enqueue(std::uint64_t{2});
  REQUIRE(second.has_value());
  CHECK(*second);

  CHECK(require_pop(ends.receiver) == 1);
  CHECK(require_pop(ends.receiver) == 2);

  TryItemResult empty = ends.receiver.try_dequeue();
  REQUIRE(empty.has_value());
  CHECK_FALSE(empty->has_value());
}

TEST_CASE("the default options build an unbounded queue") {
  auto ends = dojio::make_mpmc_queue<std::uint64_t>();
  for (std::uint64_t index = 0; index < 1000; ++index) {
    auto result = ends.first.try_enqueue(index);
    REQUIRE(result.has_value());
    REQUIRE(*result);
  }
  for (std::uint64_t index = 0; index < 1000; ++index) {
    CHECK(require_pop(ends.second) == index);
  }
}

TEST_CASE("a bounded queue refuses an item when full") {
  QueueEnds ends = make_queue(2);
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{1}).value());
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{2}).value());

  auto full = ends.sender.try_enqueue(std::uint64_t{3});
  REQUIRE(full.has_value());
  CHECK_FALSE(*full);

  // freeing a slot allows a new item
  CHECK(require_pop(ends.receiver) == 1);
  auto again = ends.sender.try_enqueue(std::uint64_t{3});
  REQUIRE(again.has_value());
  CHECK(*again);
  CHECK(require_pop(ends.receiver) == 2);
  CHECK(require_pop(ends.receiver) == 3);
}

TEST_CASE("close refuses submissions but drains the queue") {
  QueueEnds ends = make_queue(4);
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{7}).value());

  ends.sender.close();
  CHECK(ends.sender.closed());
  CHECK(ends.receiver.closed());

  auto refused = ends.sender.try_enqueue(std::uint64_t{8});
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() == dojio::QueueError::Closed);

  // the item enqueued before the close is still consumable
  CHECK(require_pop(ends.receiver) == 7);

  // drained: the non blocking and the blocking dequeue both report Closed
  TryItemResult empty = ends.receiver.try_dequeue();
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error() == dojio::QueueError::Closed);

  ItemResult blocking = ends.receiver.dequeue();
  REQUIRE_FALSE(blocking.has_value());
  CHECK(blocking.error() == dojio::QueueError::Closed);

  // closing again is a no-op, and a blocking enqueue fails immediately
  ends.receiver.close();
  CHECK(ends.receiver.closed());
  EnqueueResult enqueue = ends.sender.enqueue(std::uint64_t{9});
  REQUIRE_FALSE(enqueue.has_value());
  CHECK(enqueue.error() == dojio::QueueError::Closed);
}

TEST_CASE("a blocking enqueue waits for a free slot") {
  QueueEnds ends = make_queue(1);
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{1}).value());

  std::atomic<bool> enqueued{false};
  std::thread producer([sender = ends.sender, &enqueued]() mutable {
    EnqueueResult result = sender.enqueue(std::uint64_t{2});
    enqueued.store(result.has_value());
  });

  CHECK(require_pop(ends.receiver) == 1);
  producer.join();
  CHECK(enqueued.load());
  CHECK(require_pop(ends.receiver) == 2);
}

TEST_CASE("closing the queue wakes a blocking dequeue") {
  QueueEnds ends = make_queue(4);
  std::atomic<std::int32_t> outcome{0};
  std::thread consumer([receiver = ends.receiver, &outcome]() mutable {
    ItemResult result = receiver.dequeue();
    outcome.store(result.has_value() ? 1 : 2);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  ends.sender.close();
  consumer.join();
  // 2 means the dequeue reported Closed; 1 would mean an item was delivered
  CHECK(outcome.load() == 2);
}

TEST_CASE("multiple producers and consumers exchange every item") {
  constexpr std::uint64_t k_producers = 4;
  constexpr std::uint64_t k_consumers = 4;
  constexpr std::uint64_t k_per_producer = 2000;
  constexpr std::uint64_t k_total = k_producers * k_per_producer;

  QueueEnds ends = make_queue(32);

  std::atomic<std::uint64_t> received{0};
  std::atomic<std::uint64_t> sum{0};

  std::vector<std::thread> consumers;
  for (std::uint64_t index = 0; index < k_consumers; ++index) {
    consumers.emplace_back([receiver = ends.receiver, &received, &sum]() mutable {
      for (;;) {
        ItemResult result = receiver.dequeue();
        if (!result.has_value()) {
          break;
        }
        received.fetch_add(1);
        sum.fetch_add(*result);
      }
    });
  }

  std::vector<std::thread> producers;
  for (std::uint64_t index = 0; index < k_producers; ++index) {
    producers.emplace_back([sender = ends.sender, index]() mutable {
      const std::uint64_t base = index * k_per_producer;
      for (std::uint64_t item = 0; item < k_per_producer; ++item) {
        EnqueueResult result = sender.enqueue(base + item);
        if (!result.has_value()) {
          return;
        }
      }
    });
  }

  for (std::thread& producer : producers) {
    producer.join();
  }
  ends.sender.close();
  for (std::thread& consumer : consumers) {
    consumer.join();
  }

  CHECK(received.load() == k_total);
  const std::uint64_t expected_sum = k_total * (k_total - 1) / 2;
  CHECK(sum.load() == expected_sum);
}

TEST_CASE("the intrusive slot list preserves FIFO across slot recycling") {
  QueueEnds ends = make_queue(2);
  for (std::uint64_t round = 0; round < 1000; ++round) {
    REQUIRE(ends.sender.try_enqueue(round * 2).value());
    REQUIRE(ends.sender.try_enqueue(round * 2 + 1).value());
    CHECK(require_pop(ends.receiver) == round * 2);
    CHECK(require_pop(ends.receiver) == round * 2 + 1);
  }
}

TEST_CASE("a single recycled slot keeps FIFO order") {
  QueueEnds ends = make_queue(1);
  for (std::uint64_t value = 0; value < 1000; ++value) {
    REQUIRE(ends.sender.try_enqueue(value).value());
    CHECK(require_pop(ends.receiver) == value);
  }
}

TEST_CASE("a queue of zero capacity is rejected") {
  CHECK_THROWS_AS(dojio::make_mpmc_queue<std::uint64_t>(dojio::MpmcQueueOptions{.max_items = 0}), std::logic_error);
}

TEST_CASE("a queue of move-only items transfers their ownership") {
  auto ends = dojio::make_mpmc_queue<std::unique_ptr<std::uint64_t>>(dojio::MpmcQueueOptions{.max_items = 4});

  auto enqueued = ends.first.try_enqueue(std::make_unique<std::uint64_t>(7));
  REQUIRE(enqueued.has_value());
  CHECK(*enqueued);

  auto item = ends.second.try_dequeue();
  REQUIRE(item.has_value());
  REQUIRE(item->has_value());
  REQUIRE((*item).value() != nullptr);
  CHECK(*(*item).value() == 7);
}

TEST_CASE("closing the queue wakes a blocking enqueue on a full queue") {
  QueueEnds ends = make_queue(1);
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{1}).value());

  std::atomic<std::int32_t> outcome{0};
  std::thread producer([sender = ends.sender, &outcome]() mutable {
    EnqueueResult result = sender.enqueue(std::uint64_t{2});
    outcome.store(result.has_value() ? 1 : 2);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  ends.receiver.close();
  producer.join();
  // 2 means the enqueue reported Closed; 1 would mean the item was accepted
  CHECK(outcome.load() == 2);
}

TEST_CASE("one close wakes several ring waiters") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(4);
  constexpr std::int32_t k_waiters = 3;
  std::atomic<std::int32_t> woken_up{0};

  for (std::int32_t index = 0; index < k_waiters; ++index) {
    const dojio::OperationId id =
        ends.receiver.dequeue_with_continuation(*engine, [&woken_up](dojio::RingEngine&, ItemResult result) {
          if (!result.has_value()) {
            woken_up.fetch_add(1);
          }
        });
    CHECK(id != dojio::k_invalid_operation_id);
  }

  ends.receiver.close();
  REQUIRE(poll_until(*engine, [&woken_up] { return woken_up.load() == k_waiters; }, std::chrono::seconds{5}));
  CHECK(woken_up.load() == k_waiters);
}

TEST_CASE("the queue state is allocated from the provided memory resource") {
  std::pmr::monotonic_buffer_resource resource;
  auto ends = dojio::make_mpmc_queue<std::uint64_t>(dojio::MpmcQueueOptions{.max_items = 4}, &resource);

  REQUIRE(ends.first.try_enqueue(std::uint64_t{1}).value());
  CHECK(require_pop(ends.second) == 1);
}

TEST_CASE("enqueue_with_continuation waits for a free slot through the ring") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(1);
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{1}).value());

  bool called = false;
  bool success = false;
  const dojio::OperationId id = ends.sender.enqueue_with_continuation(
      *engine, std::uint64_t{2}, [&called, &success](dojio::RingEngine&, EnqueueResult result) {
        called = true;
        success = result.has_value();
      });
  CHECK(id != dojio::k_invalid_operation_id);

  // the continuation is armed: freeing a slot wakes it
  CHECK(require_pop(ends.receiver) == 1);
  REQUIRE(poll_until(*engine, [&called] { return called; }, std::chrono::seconds{5}));
  CHECK(success);
  CHECK(require_pop(ends.receiver) == 2);
}

TEST_CASE("dequeue_with_continuation delivers an item through the ring") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(4);

  bool called = false;
  std::optional<std::uint64_t> received;
  const dojio::OperationId id =
      ends.receiver.dequeue_with_continuation(*engine, [&called, &received](dojio::RingEngine&, ItemResult result) {
        called = true;
        if (result.has_value()) {
          received = *result;
        }
      });
  CHECK(id != dojio::k_invalid_operation_id);

  REQUIRE(ends.sender.try_enqueue(std::uint64_t{42}).value());
  REQUIRE(poll_until(*engine, [&called] { return called; }, std::chrono::seconds{5}));
  REQUIRE(received.has_value());
  CHECK(*received == 42);
}

TEST_CASE("an auto re-armed dequeue drains the queue until it is closed") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(8);

  std::vector<std::uint64_t> received;
  bool closed = false;
  const dojio::OperationId id = ends.receiver.dequeue_with_continuation(
      *engine,
      [&received, &closed](dojio::RingEngine&, ItemResult result) {
        if (result.has_value()) {
          received.push_back(*result);
        } else {
          closed = true;
        }
      },
      true);
  CHECK(id != dojio::k_invalid_operation_id);

  REQUIRE(ends.sender.try_enqueue(std::uint64_t{1}).value());
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{2}).value());
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{3}).value());
  ends.sender.close();

  REQUIRE(poll_until(*engine, [&closed] { return closed; }, std::chrono::seconds{5}));
  REQUIRE(received.size() == 3);
  CHECK(received[0] == 1);
  CHECK(received[1] == 2);
  CHECK(received[2] == 3);
}

TEST_CASE("closing the queue completes an armed dequeue with the Closed error") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(4);

  bool called = false;
  bool success = true;
  const dojio::OperationId id =
      ends.receiver.dequeue_with_continuation(*engine, [&called, &success](dojio::RingEngine&, ItemResult result) {
        called = true;
        success = result.has_value();
      });
  CHECK(id != dojio::k_invalid_operation_id);

  ends.receiver.close();
  REQUIRE(poll_until(*engine, [&called] { return called; }, std::chrono::seconds{5}));
  CHECK_FALSE(success);
}

TEST_CASE("a continuation with an immediately available item runs inline") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(4);
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{9}).value());

  bool called = false;
  std::uint64_t value = 0;
  const dojio::OperationId id =
      ends.receiver.dequeue_with_continuation(*engine, [&called, &value](dojio::RingEngine&, ItemResult result) {
        called = true;
        if (result.has_value()) {
          value = *result;
        }
      });

  CHECK(called);
  CHECK(id == dojio::k_invalid_operation_id);
  CHECK(value == 9);
}

TEST_CASE("a sender continuation on a closed queue fails immediately") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(4);
  ends.sender.close();

  bool called = false;
  bool success = true;
  const dojio::OperationId id = ends.sender.enqueue_with_continuation(
      *engine, std::uint64_t{1}, [&called, &success](dojio::RingEngine&, EnqueueResult result) {
        called = true;
        success = result.has_value();
      });

  CHECK(called);
  CHECK(id == dojio::k_invalid_operation_id);
  CHECK_FALSE(success);
}

TEST_CASE("a moved-from end behaves like a closed queue") {
  QueueEnds ends = make_queue(4);
  dojio::MpmcSender<std::uint64_t> sender = std::move(ends.sender);
  dojio::MpmcReceiver<std::uint64_t> receiver = std::move(ends.receiver);

  CHECK_FALSE(sender.closed());
  CHECK_FALSE(receiver.closed());

  dojio::MpmcSender<std::uint64_t> moved_sender = std::move(sender);
  CHECK(sender.closed());
  auto pushed = sender.try_enqueue(std::uint64_t{1});
  REQUIRE_FALSE(pushed.has_value());
  CHECK(pushed.error() == dojio::QueueError::Closed);
  sender.close(); // no-op on a moved-from handle
  CHECK(sender.closed());

  dojio::MpmcReceiver<std::uint64_t> moved_receiver = std::move(receiver);
  CHECK(receiver.closed());
  auto popped = receiver.try_dequeue();
  REQUIRE_FALSE(popped.has_value());
  CHECK(popped.error() == dojio::QueueError::Closed);

  // the moved-to handles still use the same queue
  REQUIRE(moved_sender.try_enqueue(std::uint64_t{2}).value());
  auto item = moved_receiver.try_dequeue();
  REQUIRE(item.has_value());
  REQUIRE(item->has_value());
  CHECK(**item == 2);
}

TEST_CASE("a blocking sender and a ring receiver share the same queue") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(1);
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{1}).value()); // full

  std::atomic<std::int32_t> producer_outcome{0};
  std::thread producer([sender = ends.sender, &producer_outcome]() mutable {
    EnqueueResult result = sender.enqueue(std::uint64_t{2});
    producer_outcome.store(result.has_value() ? 1 : 2);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20)); // let the producer sleep

  std::vector<std::uint64_t> received;
  bool closed = false;
  const dojio::OperationId id = ends.receiver.dequeue_with_continuation(
      *engine,
      [&received, &closed](dojio::RingEngine&, ItemResult result) {
        if (result.has_value()) {
          received.push_back(*result);
        } else {
          closed = true;
        }
      },
      true);
  CHECK(id != dojio::k_invalid_operation_id);

  REQUIRE(poll_until(*engine, [&received] { return received.size() >= 2; }, std::chrono::seconds{5}));
  producer.join();
  CHECK(producer_outcome.load() == 1);
  CHECK(received[0] == 1);
  CHECK(received[1] == 2);

  ends.receiver.close();
  REQUIRE(poll_until(*engine, [&closed] { return closed; }, std::chrono::seconds{5}));
}

TEST_CASE("closing the queue completes an armed enqueue with the Closed error") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(1);
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{1}).value()); // full

  bool called = false;
  bool success = true;
  const dojio::OperationId id = ends.sender.enqueue_with_continuation(
      *engine, std::uint64_t{2}, [&called, &success](dojio::RingEngine&, EnqueueResult result) {
        called = true;
        success = result.has_value();
      });
  CHECK(id != dojio::k_invalid_operation_id);

  ends.sender.close();
  REQUIRE(poll_until(*engine, [&called] { return called; }, std::chrono::seconds{5}));
  CHECK_FALSE(success);
}

TEST_CASE("a ring producer and a blocking consumer exchange every item") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  constexpr std::uint64_t k_total = 20000;
  QueueEnds ends = make_queue(8);

  std::atomic<std::uint64_t> received{0};
  std::atomic<std::uint64_t> checksum{0};
  std::thread consumer([receiver = ends.receiver, &received, &checksum]() mutable {
    for (;;) {
      auto result = receiver.dequeue();
      if (!result.has_value()) {
        break;
      }
      received.fetch_add(1);
      checksum.fetch_add(*result);
    }
  });

  RingProducer producer{ends.sender, engine.get(), k_total};
  producer.drive();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (received.load() < k_total && std::chrono::steady_clock::now() < deadline) {
    engine->process(dojio::RingEngine::ProcessMode::WaitOnce);
  }
  consumer.join();

  CHECK_FALSE(producer.failed);
  CHECK(received.load() == k_total);
  CHECK(checksum.load() == k_total * (k_total - 1) / 2);
}
