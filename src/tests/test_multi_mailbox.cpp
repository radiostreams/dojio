#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <dojio/fiber.hpp>
#include <dojio/multi_mailbox.hpp>

namespace {

using EnqueueResult = tl::expected<void, dojio::QueueError>;
using ItemResult = tl::expected<std::uint64_t, dojio::QueueError>;
using TryItemResult = tl::expected<std::optional<std::uint64_t>, dojio::QueueError>;

/// Keeps the mailbox handle and its two views alive for the duration of a test.
struct QueueEnds {
  dojio::MultiMailBox<std::uint64_t> mailbox;
  dojio::MultiMailBoxSender<std::uint64_t> sender;
  dojio::MultiMailBoxReceiver<std::uint64_t> receiver;
};

QueueEnds make_queue(std::uint64_t max_items) {
  dojio::MultiMailBox<std::uint64_t> mailbox =
      dojio::make_multi_mailbox<std::uint64_t>(dojio::MultiMailBoxOptions{.max_items = max_items});
  dojio::MultiMailBoxSender<std::uint64_t> sender = mailbox.sender_mailbox();
  dojio::MultiMailBoxReceiver<std::uint64_t> receiver = mailbox.receiver_mailbox();
  return QueueEnds{std::move(mailbox), std::move(sender), std::move(receiver)};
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
std::uint64_t require_pop(dojio::MultiMailBoxReceiver<std::uint64_t>& receiver) {
  TryItemResult result = receiver.try_dequeue();
  REQUIRE(result.has_value());
  REQUIRE(result->has_value());
  return **result;
}

/// Re-arming ring producer used by the stress test: enqueues 0..total-1 through
/// enqueue_with_continuation and closes the queue when done.
struct RingProducer {
  dojio::MultiMailBoxSender<std::uint64_t> sender;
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

TEST_CASE("make_multi_mailbox builds a FIFO queue") {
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
  QueueEnds ends = make_queue(std::numeric_limits<std::uint64_t>::max());
  for (std::uint64_t index = 0; index < 1000; ++index) {
    auto result = ends.sender.try_enqueue(index);
    REQUIRE(result.has_value());
    REQUIRE(*result);
  }
  for (std::uint64_t index = 0; index < 1000; ++index) {
    CHECK(require_pop(ends.receiver) == index);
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
  CHECK_THROWS_AS(dojio::make_multi_mailbox<std::uint64_t>(dojio::MultiMailBoxOptions{.max_items = 0}),
                  std::logic_error);
}

TEST_CASE("a queue of move-only items transfers their ownership") {
  auto mailbox = dojio::make_multi_mailbox<std::unique_ptr<std::uint64_t>>(dojio::MultiMailBoxOptions{.max_items = 4});
  auto sender = mailbox.sender_mailbox();
  auto receiver = mailbox.receiver_mailbox();

  auto enqueued = sender.try_enqueue(std::make_unique<std::uint64_t>(7));
  REQUIRE(enqueued.has_value());
  CHECK(*enqueued);

  auto item = receiver.try_dequeue();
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
  dojio::MultiMailBox<std::uint64_t> mailbox =
      dojio::make_multi_mailbox<std::uint64_t>(dojio::MultiMailBoxOptions{.max_items = 4}, &resource);
  auto sender = mailbox.sender_mailbox();
  auto receiver = mailbox.receiver_mailbox();

  REQUIRE(sender.try_enqueue(std::uint64_t{1}).value());
  CHECK(require_pop(receiver) == 1);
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

TEST_CASE("a moved-from view behaves like a closed queue") {
  QueueEnds ends = make_queue(4);
  dojio::MultiMailBoxSender<std::uint64_t> sender = ends.sender;
  dojio::MultiMailBoxReceiver<std::uint64_t> receiver = ends.receiver;

  CHECK_FALSE(sender.closed());
  CHECK_FALSE(receiver.closed());

  dojio::MultiMailBoxSender<std::uint64_t> moved_sender = std::move(sender);
  CHECK(sender.closed());
  auto pushed = sender.try_enqueue(std::uint64_t{1});
  REQUIRE_FALSE(pushed.has_value());
  CHECK(pushed.error() == dojio::QueueError::Closed);
  sender.close(); // no-op on a moved-from handle
  CHECK(sender.closed());

  dojio::MultiMailBoxReceiver<std::uint64_t> moved_receiver = std::move(receiver);
  CHECK(receiver.closed());
  auto popped = receiver.try_dequeue();
  REQUIRE_FALSE(popped.has_value());
  CHECK(popped.error() == dojio::QueueError::Closed);

  // the moved-to handles still use the same mailbox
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

namespace {

/// Memory resource counting the upstream allocations, to prove the node pool reaches a
/// high-water mark and stops allocating.
class CountingResource final : public std::pmr::memory_resource {
public:
  explicit CountingResource(std::pmr::memory_resource* upstream)
      : upstream_(upstream == nullptr ? std::pmr::new_delete_resource() : upstream) {}

  [[nodiscard]] std::uint64_t allocations() const noexcept { return allocations_.load(); }

private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    allocations_.fetch_add(1);
    return upstream_->allocate(bytes, alignment);
  }
  void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override {
    upstream_->deallocate(pointer, bytes, alignment);
  }
  [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }

  std::pmr::memory_resource* upstream_;
  std::atomic<std::uint64_t> allocations_{0};
};

} // namespace

TEST_CASE("MultiMailBox starts with a one item capacity and grows on demand") {
  QueueEnds ends = make_queue(1);
  CHECK(ends.sender.try_enqueue(std::uint64_t{1}).value());
  auto full = ends.sender.try_enqueue(std::uint64_t{2});
  REQUIRE(full.has_value());
  CHECK_FALSE(*full);
  CHECK(require_pop(ends.receiver) == 1);

  QueueEnds growing = make_queue(std::numeric_limits<std::uint64_t>::max());
  constexpr std::uint64_t k_total = 4096;
  for (std::uint64_t value = 0; value < k_total; ++value) {
    REQUIRE(growing.sender.try_enqueue(value).value());
  }
  CHECK(growing.sender.pending_items() == k_total);
  for (std::uint64_t value = 0; value < k_total; ++value) {
    CHECK(require_pop(growing.receiver) == value);
  }
  CHECK(growing.sender.pending_items() == 0);
}

TEST_CASE("dequeue_for waits for an item, times out, and reports Closed") {
  QueueEnds ends = make_queue(4);

  const auto begin = std::chrono::steady_clock::now();
  auto timeout = ends.receiver.dequeue_for(std::chrono::milliseconds{20});
  REQUIRE(timeout.has_value());
  CHECK_FALSE(timeout->has_value());
  CHECK(std::chrono::steady_clock::now() - begin >= std::chrono::milliseconds{15});

  std::thread producer([sender = ends.sender]() mutable {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    static_cast<void>(sender.try_enqueue(std::uint64_t{42}));
  });
  auto item = ends.receiver.dequeue_for(std::chrono::seconds{5});
  REQUIRE(item.has_value());
  REQUIRE(item->has_value());
  CHECK(**item == 42);
  producer.join();

  ends.sender.close();
  auto closed = ends.receiver.dequeue_for(std::chrono::seconds{1});
  REQUIRE_FALSE(closed.has_value());
  CHECK(closed.error() == dojio::QueueError::Closed);
}

TEST_CASE("the MultiMailBox node pool reuses its storage after warm-up") {
  CountingResource resource{std::pmr::new_delete_resource()};
  dojio::MultiMailBox<std::uint64_t> mailbox =
      dojio::make_multi_mailbox<std::uint64_t>(dojio::MultiMailBoxOptions{}, &resource);
  auto sender = mailbox.sender_mailbox();
  auto receiver = mailbox.receiver_mailbox();

  constexpr std::uint64_t k_total = 4096;
  for (std::uint64_t value = 0; value < k_total; ++value) {
    REQUIRE(sender.try_enqueue(value).value());
    CHECK(require_pop(receiver) == value);
  }
  const std::uint64_t warmed_up = resource.allocations();
  for (std::uint64_t value = 0; value < k_total; ++value) {
    REQUIRE(sender.try_enqueue(value).value());
    CHECK(require_pop(receiver) == value);
  }
  CHECK(resource.allocations() == warmed_up);
}

TEST_CASE("a burst of pushes wakes several armed ring receivers") {
  std::unique_ptr<dojio::RingEngine> engine = make_engine();
  QueueEnds ends = make_queue(8);
  constexpr std::int32_t k_waiters = 3;
  std::atomic<std::int32_t> delivered{0};

  for (std::int32_t index = 0; index < k_waiters; ++index) {
    const dojio::OperationId id =
        ends.receiver.dequeue_with_continuation(*engine, [&delivered](dojio::RingEngine&, ItemResult result) {
          if (result.has_value()) {
            delivered.fetch_add(1);
          }
        });
    CHECK(id != dojio::k_invalid_operation_id);
  }

  REQUIRE(ends.sender.try_enqueue(std::uint64_t{1}).value());
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{2}).value());
  REQUIRE(ends.sender.try_enqueue(std::uint64_t{3}).value());

  REQUIRE(poll_until(*engine, [&delivered] { return delivered.load() == k_waiters; }, std::chrono::seconds{5}));
  ends.sender.close();
}

TEST_CASE("MultiMailBox dequeue and bounded enqueue suspend effio fibers") {
  QueueEnds ends = make_queue(1);

  auto result = dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 64}}, [&] {
    std::vector<std::uint64_t> received;
    bool sender_ran = false;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&] {
        for (std::int32_t index = 0; index < 2; ++index) {
          ItemResult item = ends.receiver.dequeue();
          if (item.has_value()) {
            received.push_back(*item);
          }
        }
      });
      sw.fork([&] {
        sender_ran = true;
        CHECK(ends.sender.try_enqueue(std::uint64_t{1}).value());
        CHECK(ends.sender.enqueue(std::uint64_t{2}).has_value());
      });
    });
    return sender_ran && received.size() == 2 && received[0] == 1 && received[1] == 2;
  });
  REQUIRE(result.has_value());
  CHECK(*result);
}

TEST_CASE("MultiMailBox close wakes an effio fiber blocked in dequeue") {
  QueueEnds ends = make_queue(4);

  auto result = dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 64}}, [&] {
    bool closed = false;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&] {
        ItemResult item = ends.receiver.dequeue();
        closed = !item.has_value() && item.error() == dojio::QueueError::Closed;
      });
      sw.fork([&] {
        dojio::effio::yield();
        ends.sender.close();
      });
    });
    return closed;
  });
  REQUIRE(result.has_value());
  CHECK(*result);
}

TEST_CASE("effio::register_mailbox splits a MultiMailBox into sender and fiber receiver") {
  auto [sender, receiver] = dojio::effio::register_mailbox(dojio::make_multi_mailbox<std::uint64_t>());

  auto result = dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 64}}, [&] {
    bool sibling_ran = false;
    std::uint64_t received = 0;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&] {
        for (std::int32_t index = 0; index < 2; ++index) {
          auto item = receiver.dequeue();
          if (item.has_value()) {
            received += *item;
          }
        }
      });
      sw.fork([&] {
        sibling_ran = true;
        dojio::effio::yield();
        static_cast<void>(sender.try_enqueue(std::uint64_t{456}));
        dojio::effio::yield();
        static_cast<void>(sender.try_enqueue(std::uint64_t{456}));
      });
    });
    return sibling_ran && received == 912;
  });
  REQUIRE(result.has_value());
  CHECK(*result);
}

TEST_CASE("MultiMailBox dequeue_for honors short timeouts without immediate expiry") {
  QueueEnds ends = make_queue(4);
  const auto start = std::chrono::steady_clock::now();
  auto res = ends.receiver.dequeue_for(std::chrono::milliseconds{2});
  const auto elapsed = std::chrono::steady_clock::now() - start;
  REQUIRE(res.has_value());
  CHECK_FALSE(res->has_value());
  CHECK(elapsed >= std::chrono::milliseconds{1});
}
