#include <doctest/doctest.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <dojio/memory_pool.hpp>
#include <dojio/ring_engine.hpp>

namespace {

/// borrow() that fails the test case when the pool is exhausted.
dojio::RegisteredBuffer borrow_or_fail(dojio::RegisteredMemoryPool& pool) {
  auto result = pool.borrow();
  REQUIRE(result.has_value());
  return std::move(result).value();
}

} // namespace

TEST_CASE("RegisteredMemoryPool::create returns a tl::expected carrying the pool or a DojioError") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 4096, 4);
  REQUIRE(pool_result.has_value());
  CHECK(pool_result->capacity() == 4);
  CHECK(pool_result->buffer_size() == 4096);
  CHECK(pool_result->available() == 4);
}

TEST_CASE("page_size() caches the sysconf(3) value in a function-local static") {
  CHECK(dojio::page_size() > 0);
  CHECK(dojio::page_size() == dojio::page_size());
  CHECK(dojio::page_size() == static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE)));
}

TEST_CASE("RegisteredMemoryPool borrow/return tracks the active counter") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 4096, 8);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;
  CHECK(pool.capacity() == 8);
  CHECK(pool.buffer_size() == 4096);
  CHECK(pool.active_count() == 0);
  CHECK(pool.available() == 8);
  {
    dojio::RegisteredBuffer buf = borrow_or_fail(pool);
    CHECK(static_cast<bool>(buf));
    CHECK(buf.data() != nullptr);
    CHECK(buf.size() == 0);
    CHECK(buf.capacity() == 4096);
    CHECK(pool.active_count() == 1);
    std::memset(buf.data(), 0xAB, buf.capacity());
    // the backing memory is whole mmap'ed pages, every chunk is cache-line aligned
    const std::size_t cache_line = dojio::cache_line_size();
    const long page = ::sysconf(_SC_PAGESIZE);
    CHECK(reinterpret_cast<std::uintptr_t>(pool.base()) % static_cast<std::uintptr_t>(page) == 0);
    CHECK(reinterpret_cast<std::uintptr_t>(buf.data()) % static_cast<std::uintptr_t>(cache_line) == 0);
  }
  CHECK(pool.active_count() == 0);
  CHECK(pool.available() == 8);
}

TEST_CASE("chunks are cache-line aligned even when buffer_size is not a multiple of it") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 100, 4);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;
  const std::size_t cache_line = dojio::cache_line_size();
  std::vector<dojio::RegisteredBuffer> bufs;
  for (std::int32_t i = 0; i < 4; ++i) {
    bufs.push_back(borrow_or_fail(pool));
  }
  for (const auto& b : bufs) {
    CHECK(b.capacity() == 100);
    CHECK(reinterpret_cast<std::uintptr_t>(b.data()) % static_cast<std::uintptr_t>(cache_line) == 0);
  }
}

TEST_CASE("RegisteredMemoryPool exhaustion returns a DojioError and buffers are reusable") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64, 4);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;
  std::vector<dojio::RegisteredBuffer> bufs;
  for (std::int32_t i = 0; i < 4; ++i) {
    bufs.push_back(borrow_or_fail(pool));
  }
  CHECK(pool.active_count() == 4);
  auto exhausted = pool.borrow();
  CHECK_FALSE(exhausted.has_value());
  CHECK(exhausted.error().opcode == dojio::ErrorOpcode::MemoryPoolExhausted);
  CHECK_FALSE(exhausted.error().message.empty());
  bufs.clear();
  CHECK(pool.active_count() == 0);
  // buffers can be borrowed again after being returned
  dojio::RegisteredBuffer buf = borrow_or_fail(pool);
  CHECK(pool.active_count() == 1);
}

TEST_CASE("a second RegisteredMemoryPool on the same ring fails without crashing and leaves the first usable") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  auto first_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64, 2);
  REQUIRE(first_result.has_value());
  auto& first = *first_result;
  // the ring already has fixed buffers registered: the second registration is rejected
  auto second_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64, 2);
  REQUIRE_FALSE(second_result.has_value());
  CHECK(second_result.error().opcode == dojio::ErrorOpcode::MemoryPoolRegisterBuffers);
  CHECK_FALSE(second_result.error().message.empty());
  // the failed pool must not have unregistered the first pool's fixed buffers:
  // a READ_FIXED through a buffer of the first pool still succeeds
  const std::string path = "/tmp/dojio_pool_test_second_pool";
  {
    const std::int32_t raw_fd = static_cast<std::int32_t>(::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644));
    REQUIRE(raw_fd >= 0);
    REQUIRE(::write(raw_fd, "still-registered", 17) == 17);
    ::close(raw_fd);
  }
  dojio::FileDescriptor fd{-1};
  engine->submit(dojio::open(path, dojio::OpenFlag::read),
                 [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                   REQUIRE(r.has_value());
                   fd = r->fd;
                 });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  REQUIRE(fd.value() >= 0);

  bool read_ok = false;
  engine->submit(dojio::pread(fd, 0, borrow_or_fail(first)),
                 [&](dojio::RingEngine&, dojio::Result<dojio::PreadResult<dojio::RegisteredBuffer>> r) {
                   REQUIRE(r.has_value());
                   CHECK(r->size == 17);
                   read_ok = true;
                 });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(read_ok);
  CHECK(first.active_count() == 0);

  engine->submit(dojio::close(fd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  ::unlink(path.c_str());
  CHECK(engine->count_operations(dojio::RingEngine::OperationState::Failed) == 0);
}

TEST_CASE("RegisteredBuffer move semantics transfer ownership") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 128, 2);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;
  dojio::RegisteredBuffer a = borrow_or_fail(pool);
  const std::byte* data = a.data();
  dojio::RegisteredBuffer b = std::move(a);
  CHECK_FALSE(static_cast<bool>(a));
  CHECK(static_cast<bool>(b));
  CHECK(b.data() == data);
  CHECK(pool.active_count() == 1);
}

TEST_CASE("RegisteredBuffer::append fills the chunk and checks the capacity") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 8, 2);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;
  dojio::RegisteredBuffer buf = borrow_or_fail(pool);
  CHECK(buf.size() == 0);
  CHECK(buf.capacity() == 8);

  buf.append(std::string_view{"hello"});
  CHECK(buf.size() == 5);
  CHECK(std::memcmp(buf.data(), "hello", 5) == 0);

  // a span of bytes is appended right after the text
  const std::array<std::byte, 2> tail{std::byte{'!'}, std::byte{'?'}};
  buf.append(tail);
  CHECK(buf.size() == 7);
  CHECK(std::memcmp(buf.data(), "hello!?", 7) == 0);

  // the capacity is checked: 7 + 2 bytes do not fit in the 8-byte chunk
  CHECK_THROWS_AS(buf.append(std::string_view{"no"}), std::logic_error);
  CHECK_THROWS_AS(buf.append(std::array<std::byte, 2>{}), std::logic_error);
  CHECK(buf.size() == 7);

  // resize records a length (e.g. after a receive) but cannot exceed the capacity
  buf.resize(2);
  CHECK(buf.size() == 2);
  CHECK_THROWS_AS(buf.resize(9), std::logic_error);
  CHECK(buf.size() == 2);

  // clear() resets the length: the next append starts at the beginning of the chunk
  buf.clear();
  CHECK(buf.size() == 0);
  buf.append(std::string_view{"ab"});
  CHECK(buf.size() == 2);
  CHECK(std::memcmp(buf.data(), "ab", 2) == 0);

  // a moved-from buffer is empty
  dojio::RegisteredBuffer moved = std::move(buf);
  CHECK(buf.size() == 0);
  CHECK(moved.size() == 2);
  CHECK(pool.active_count() == 1);
}

TEST_CASE("RegisteredBuffer is usable as an io_uring fixed buffer for read") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  // prepare a file with known content
  const std::string path = "/tmp/dojio_pool_test_file";
  {
    const std::int32_t fd = static_cast<std::int32_t>(::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644));
    REQUIRE(fd >= 0);
    const char* content = "fixed-buffer-content";
    REQUIRE(::write(fd, content, 20) == 20);
    ::close(fd);
  }
  dojio::FileDescriptor fd{-1};
  engine->submit(dojio::open(path, dojio::OpenFlag::read),
                 [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                   REQUIRE(r.has_value());
                   fd = r->fd;
                 });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  REQUIRE(fd.value() >= 0);

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 4096, 4);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;
  std::vector<std::byte> out;
  engine->submit(dojio::pread(fd, 0, borrow_or_fail(pool)),
                 [&](dojio::RingEngine&, dojio::Result<dojio::PreadResult<dojio::RegisteredBuffer>> r) {
                   REQUIRE(r.has_value());
                   CHECK(r->size == 20);
                   const auto& buf = r->buffer;
                   // the received byte count is recorded by the buffer (like a vector resize)
                   CHECK(buf.size() == 20);
                   CHECK(buf.capacity() == 4096);
                   out.assign(buf.data(), buf.data() + r->size);
                 });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(out.size() == 20);
  CHECK(std::memcmp(out.data(), "fixed-buffer-content", 20) == 0);
  CHECK(engine->count_operations(dojio::RingEngine::OperationState::Completed) == 2);

  engine->submit(dojio::close(fd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  ::unlink(path.c_str());
}

TEST_CASE("the pool holds its own reference on the ring and outlives the RingEngine") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 16});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  {
    auto pool = dojio::RegisteredMemoryPool::create(engine->ring(), 64, 2);
    REQUIRE(pool.has_value());
    // the pool duplicated the ring fd with close-on-exec: it owns a reference on the
    // io_uring instance and stays fully usable after the engine dropped its own
    engine.reset();
    dojio::RegisteredBuffer buf = borrow_or_fail(*pool);
    CHECK(static_cast<bool>(buf));
    std::memset(buf.data(), 0x5A, buf.size());
    CHECK(pool->active_count() == 1);
    buf = dojio::RegisteredBuffer{};
    CHECK(pool->active_count() == 0);
  } // destroying the pool unregisters the fixed buffers and closes the duplicated fd
}

TEST_CASE("the pool is movable and the borrowed buffers stay valid across the move") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 16});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  auto pool = dojio::RegisteredMemoryPool::create(engine->ring(), 64, 2);
  REQUIRE(pool.has_value());
  dojio::RegisteredBuffer buf = borrow_or_fail(*pool);
  const std::byte* data = buf.data();
  // move construction transfers the pimpl: the buffer references the implementation,
  // not the handle, so a borrowed buffer stays valid
  dojio::RegisteredMemoryPool moved = std::move(*pool);
  CHECK(moved.capacity() == 2);
  CHECK(moved.active_count() == 1);
  CHECK(buf.data() == data);
  // move assignment transfers it once more
  *pool = std::move(moved);
  CHECK(pool->active_count() == 1);
  CHECK(buf.data() == data);
  // releasing the buffer returns the chunk to the pool that now owns the pimpl
  buf = dojio::RegisteredBuffer{};
  CHECK(pool->active_count() == 0);
  CHECK(pool->available() == 2);
}

TEST_CASE("Pool invariant: destroying the pool with an active buffer terminates") {
  const std::int32_t pid = static_cast<std::int32_t>(::fork());
  REQUIRE(pid >= 0);
  if (pid == 0) {
    // child: destroy the pool while a buffer is still borrowed -> must terminate.
    // reset the signal handlers inherited from doctest so the child dies cleanly.
    ::signal(SIGABRT, SIG_DFL);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 16});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    // the buffer is declared first so it outlives the pool: destroying the pool with
    // one active buffer violates the invariant
    dojio::RegisteredBuffer buf;
    {
      auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64, 2);
      REQUIRE(pool_result.has_value());
      buf = borrow_or_fail(*pool_result);
    }
    (void)buf;
    ::_exit(0); // not reached
  }
  std::int32_t status = 0;
  REQUIRE(::waitpid(static_cast<pid_t>(pid), &status, 0) == pid);
  CHECK(WIFSIGNALED(status));
}

TEST_CASE("a second pool on the same ring fails with MemoryPoolRegisterBuffers (EBUSY) without crashing, and the first "
          "pool keeps working") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 16});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  auto first = dojio::RegisteredMemoryPool::create(engine->ring(), 64, 2);
  REQUIRE(first.has_value());
  // the ring already has a fixed-buffer table: registering a second one fails with
  // EBUSY. The failure must be reported as a MemoryPoolRegisterBuffers DojioError
  // carrying the real kernel error (not crash in the destructor of a half-built pool)
  auto second = dojio::RegisteredMemoryPool::create(engine->ring(), 64, 2);
  REQUIRE_FALSE(second.has_value());
  CHECK(second.error().opcode == dojio::ErrorOpcode::MemoryPoolRegisterBuffers);
  const std::string ebusy = std::error_code(EBUSY, std::generic_category()).message();
  CHECK(second.error().message.find(ebusy) != std::string::npos);
  // the first pool is unaffected and still usable
  dojio::RegisteredBuffer buf = borrow_or_fail(*first);
  CHECK(first->active_count() == 1);
  buf = dojio::RegisteredBuffer{};
  CHECK(first->active_count() == 0);
}

TEST_CASE("RegisteredMemoryPool concurrent borrow and return across multiple threads preserves chunk exclusivity") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  constexpr std::uint64_t k_pool_size = 16U;
  constexpr std::uint64_t k_buffer_size = 128U;
  constexpr std::uint32_t k_threads = 8U;
  constexpr std::uint32_t k_iterations = 25000U;

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), k_buffer_size, k_pool_size);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;

  std::array<std::atomic<std::uint32_t>, k_pool_size> in_use{};
  std::atomic<std::uint64_t> total_borrows{0U};
  std::atomic<std::uint64_t> duplicate_detections{0U};
  std::atomic<std::uint64_t> payload_mismatches{0U};
  std::atomic<bool> start_flag{false};

  std::vector<std::thread> workers;
  workers.reserve(k_threads);
  for (std::uint32_t tid = 0U; tid < k_threads; ++tid) {
    workers.emplace_back([&, tid] {
      while (!start_flag.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      const std::byte tag = static_cast<std::byte>(tid + 1U);
      std::uint32_t completed = 0U;
      while (completed < k_iterations) {
        auto borrowed = pool.borrow();
        if (!borrowed.has_value()) {
          if (borrowed.error().opcode != dojio::ErrorOpcode::MemoryPoolExhausted) {
            payload_mismatches.fetch_add(1U, std::memory_order_relaxed);
          }
          std::this_thread::yield();
          continue;
        }
        dojio::RegisteredBuffer buf = std::move(borrowed).value();
        const std::uint16_t idx = buf.index();
        if (in_use[idx].exchange(1U, std::memory_order_acquire) != 0U) {
          duplicate_detections.fetch_add(1U, std::memory_order_relaxed);
        }

        // Write and verify this thread's tag across the whole chunk.
        std::memset(buf.data(), static_cast<int>(tag), static_cast<std::size_t>(buf.capacity()));
        for (std::uint64_t b = 0U; b < buf.capacity(); ++b) {
          if (buf.data()[b] != tag) {
            payload_mismatches.fetch_add(1U, std::memory_order_relaxed);
            break;
          }
        }

        // Release exclusive-use marker before returning the chunk to the pool.
        in_use[idx].store(0U, std::memory_order_release);
        completed += 1U;
      }
      total_borrows.fetch_add(completed, std::memory_order_relaxed);
    });
  }

  start_flag.store(true, std::memory_order_release);
  for (auto& worker : workers) {
    worker.join();
  }

  CHECK(duplicate_detections.load() == 0U);
  CHECK(payload_mismatches.load() == 0U);
  CHECK(total_borrows.load() == static_cast<std::uint64_t>(k_threads) * static_cast<std::uint64_t>(k_iterations));
  CHECK(pool.active_count() == 0U);
  CHECK(pool.available() == k_pool_size);

  // Verify every single chunk index 0..k_pool_size-1 is still present exactly once.
  std::array<bool, k_pool_size> seen{};
  std::vector<dojio::RegisteredBuffer> all_bufs;
  all_bufs.reserve(k_pool_size);
  for (std::uint64_t i = 0U; i < k_pool_size; ++i) {
    dojio::RegisteredBuffer buf = borrow_or_fail(pool);
    REQUIRE(buf.index() < k_pool_size);
    CHECK_FALSE(seen[buf.index()]);
    seen[buf.index()] = true;
    all_bufs.push_back(std::move(buf));
  }
  CHECK(pool.available() == 0U);
  CHECK_FALSE(pool.borrow().has_value());
}

TEST_CASE("RegisteredBuffer can be borrowed on one thread and destroyed on worker threads") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  constexpr std::uint64_t k_pool_size = 8U;
  constexpr std::uint64_t k_buffer_size = 64U;
  constexpr std::uint32_t k_workers = 4U;
  constexpr std::uint32_t k_total_items = 20000U;

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), k_buffer_size, k_pool_size);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;

  struct Item {
    dojio::RegisteredBuffer buffer;
    std::uint32_t seq = 0U;
  };

  std::mutex mtx;
  std::condition_variable cv;
  std::deque<Item> queue;
  bool done = false;
  std::atomic<std::uint32_t> processed{0U};
  std::atomic<std::uint32_t> mismatches{0U};

  std::vector<std::thread> consumers;
  consumers.reserve(k_workers);
  for (std::uint32_t w = 0U; w < k_workers; ++w) {
    consumers.emplace_back([&] {
      while (true) {
        Item item{};
        {
          std::unique_lock<std::mutex> lock(mtx);
          cv.wait(lock, [&] { return !queue.empty() || done; });
          if (queue.empty()) {
            return;
          }
          item = std::move(queue.front());
          queue.pop_front();
        }
        std::uint32_t recorded = 0U;
        if (item.buffer.size() == sizeof(recorded)) {
          std::memcpy(&recorded, item.buffer.data(), sizeof(recorded));
        }
        if (recorded != item.seq) {
          mismatches.fetch_add(1U, std::memory_order_relaxed);
        }
        processed.fetch_add(1U, std::memory_order_relaxed);
        // item.buffer is destroyed here on the worker thread, returning its chunk atomically
      }
    });
  }

  for (std::uint32_t seq = 1U; seq <= k_total_items; ++seq) {
    dojio::RegisteredBuffer buf;
    while (true) {
      auto borrowed = pool.borrow();
      if (borrowed.has_value()) {
        buf = std::move(borrowed).value();
        break;
      }
      std::this_thread::yield();
    }
    const auto bytes = std::as_bytes(std::span<const std::uint32_t, 1>(&seq, 1U));
    buf.append(bytes);
    {
      std::lock_guard<std::mutex> lock(mtx);
      queue.push_back(Item{std::move(buf), seq});
    }
    cv.notify_one();
  }

  {
    std::lock_guard<std::mutex> lock(mtx);
    done = true;
  }
  cv.notify_all();
  for (auto& consumer : consumers) {
    consumer.join();
  }

  CHECK(processed.load() == k_total_items);
  CHECK(mismatches.load() == 0U);
  CHECK(pool.active_count() == 0U);
  CHECK(pool.available() == k_pool_size);
}

TEST_CASE("RegisteredMemoryPool high-contention ABA stress test with 2 chunks") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  constexpr std::uint64_t k_pool_size = 2U;
  constexpr std::uint32_t k_threads = 6U;
  constexpr std::uint32_t k_iterations = 20000U;

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64U, k_pool_size);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;

  std::array<std::atomic<std::uint32_t>, k_pool_size> in_use{};
  std::atomic<std::uint64_t> errors{0U};

  std::vector<std::thread> threads;
  threads.reserve(k_threads);
  for (std::uint32_t t = 0U; t < k_threads; ++t) {
    threads.emplace_back([&] {
      std::uint32_t done_count = 0U;
      while (done_count < k_iterations) {
        auto borrowed = pool.borrow();
        if (!borrowed.has_value()) {
          continue;
        }
        const std::uint16_t idx = borrowed->index();
        if (idx >= k_pool_size || in_use[idx].exchange(1U, std::memory_order_acquire) != 0U) {
          errors.fetch_add(1U, std::memory_order_relaxed);
        }
        in_use[idx].store(0U, std::memory_order_release);
        done_count += 1U;
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }

  CHECK(errors.load() == 0U);
  CHECK(pool.active_count() == 0U);
  CHECK(pool.available() == k_pool_size);
  dojio::RegisteredBuffer a = borrow_or_fail(pool);
  dojio::RegisteredBuffer b = borrow_or_fail(pool);
  CHECK(a.index() != b.index());
  CHECK(pool.available() == 0U);
}

#if defined(__linux__)

TEST_CASE("borrow_with_continuation runs inline when a buffer is available") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 128U, 2U);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;

  bool ran = false;
  auto move_only = std::make_unique<std::int32_t>(42);
  const dojio::OperationId op_id = pool.borrow_with_continuation(
      *engine, [&ran, token = std::move(move_only)](dojio::RingEngine&, dojio::Result<dojio::RegisteredBuffer> res) {
        REQUIRE(res.has_value());
        CHECK(res->capacity() == 128U);
        CHECK(*token == 42);
        ran = true;
      });
  CHECK(op_id == dojio::k_invalid_operation_id);
  CHECK(ran);
  CHECK(pool.active_count() == 0U);
  CHECK(pool.available() == 2U);
}

TEST_CASE("borrow_with_continuation parks when empty and wakes when a buffer is returned") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64U, 2U);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;

  dojio::RegisteredBuffer held0 = borrow_or_fail(pool);
  dojio::RegisteredBuffer held1 = borrow_or_fail(pool);
  CHECK(pool.available() == 0U);

  std::int32_t woken = 0;
  std::vector<dojio::RegisteredBuffer> received;
  auto move_only = std::make_unique<std::int32_t>(7);
  const dojio::OperationId id0 =
      pool.borrow_with_continuation(*engine, [&woken, &received, token = std::move(move_only)](
                                                 dojio::RingEngine&, dojio::Result<dojio::RegisteredBuffer> res) {
        REQUIRE(res.has_value());
        CHECK(*token == 7);
        woken += 1;
        received.push_back(std::move(res).value());
      });
  const dojio::OperationId id1 = pool.borrow_with_continuation(
      *engine, [&woken, &received](dojio::RingEngine&, dojio::Result<dojio::RegisteredBuffer> res) {
        REQUIRE(res.has_value());
        woken += 1;
        received.push_back(std::move(res).value());
      });
  CHECK(id0 != dojio::k_invalid_operation_id);
  CHECK(id1 != dojio::k_invalid_operation_id);
  CHECK(woken == 0);

  // Returning one buffer wakes exactly one waiter.
  held0 = dojio::RegisteredBuffer{};
  engine->process(dojio::RingEngine::ProcessMode::WaitOnce);
  CHECK(woken == 1);
  CHECK(received.size() == 1U);

  // Returning the second buffer wakes the second waiter.
  held1 = dojio::RegisteredBuffer{};
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(woken == 2);
  CHECK(received.size() == 2U);
  CHECK(received[0].index() != received[1].index());

  received.clear();
  CHECK(pool.available() == 2U);
}

TEST_CASE("borrow_with_continuation reparks when a woken buffer is stolen before wakeup") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64U, 1U);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;

  dojio::RegisteredBuffer held = borrow_or_fail(pool);

  bool delivered = false;
  const dojio::OperationId id = pool.borrow_with_continuation(
      *engine, [&delivered](dojio::RingEngine&, dojio::Result<dojio::RegisteredBuffer> res) {
        REQUIRE(res.has_value());
        delivered = true;
      });
  CHECK(id != dojio::k_invalid_operation_id);

  // Release (which writes a token to eventfd) and immediately steal the buffer before
  // the ring runs: the waiter must consume the token, see the pool empty, and re-park.
  held = dojio::RegisteredBuffer{};
  dojio::RegisteredBuffer stolen = borrow_or_fail(pool);
  engine->process(dojio::RingEngine::ProcessMode::WaitOnce);
  CHECK_FALSE(delivered);

  // Now return the stolen buffer: the re-parked waiter must wake and receive it.
  stolen = dojio::RegisteredBuffer{};
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(delivered);
  CHECK(pool.available() == 1U);
}

TEST_CASE("borrow_with_continuation supports cancellation via RingEngine::cancel") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64U, 1U);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;

  dojio::RegisteredBuffer held = borrow_or_fail(pool);

  bool cancelled = false;
  const dojio::OperationId id = pool.borrow_with_continuation(
      *engine, [&cancelled](dojio::RingEngine&, dojio::Result<dojio::RegisteredBuffer> res) {
        REQUIRE_FALSE(res.has_value());
        CHECK(std::holds_alternative<dojio::Cancelled>(res.error()));
        cancelled = true;
      });
  REQUIRE(id != dojio::k_invalid_operation_id);
  CHECK(engine->cancel(id));
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(cancelled);

  held = dojio::RegisteredBuffer{};
  CHECK(pool.available() == 1U);

  // Subsequent borrows still work cleanly after cancellation.
  bool got_buffer = false;
  const dojio::OperationId next_id = pool.borrow_with_continuation(
      *engine, [&got_buffer](dojio::RingEngine&, dojio::Result<dojio::RegisteredBuffer> res) {
        REQUIRE(res.has_value());
        got_buffer = true;
      });
  CHECK(next_id == dojio::k_invalid_operation_id);
  CHECK(got_buffer);
}

TEST_CASE("borrow_with_continuation cleans up when RingEngine is destroyed before the pool") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64U, 1U);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;

  dojio::RegisteredBuffer held = borrow_or_fail(pool);
  bool called = false;
  const dojio::OperationId id = pool.borrow_with_continuation(
      *engine, [&called](dojio::RingEngine&, dojio::Result<dojio::RegisteredBuffer>) { called = true; });
  REQUIRE(id != dojio::k_invalid_operation_id);

  // Destroying the engine tears down the pending action and its WaiterGuard, so
  // destroying the pool afterwards must succeed cleanly.
  engine.reset();
  CHECK_FALSE(called);
  held = dojio::RegisteredBuffer{};
  CHECK(pool.available() == 1U);
}

TEST_CASE("Pool invariant: destroying the pool with a parked borrow_with_continuation waiter terminates") {
  const std::int32_t pid = static_cast<std::int32_t>(::fork());
  REQUIRE(pid >= 0);
  if (pid == 0) {
    ::signal(SIGABRT, SIG_DFL);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 16});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    {
      auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64U, 1U);
      REQUIRE(pool_result.has_value());
      dojio::RegisteredBuffer held = borrow_or_fail(*pool_result);
      const dojio::OperationId id = pool_result->borrow_with_continuation(
          *engine, [](dojio::RingEngine&, dojio::Result<dojio::RegisteredBuffer>) {});
      REQUIRE(id != dojio::k_invalid_operation_id);
      // Return the active buffer so available() == capacity(), leaving ONLY the parked
      // waiter live in `engine` when `pool_result` is destroyed at scope exit.
      held = dojio::RegisteredBuffer{};
    }
    ::_exit(0); // not reached
  }
  std::int32_t status = 0;
  REQUIRE(::waitpid(static_cast<pid_t>(pid), &status, 0) == pid);
  CHECK(WIFSIGNALED(status));
}

TEST_CASE("borrow_with_continuation wakes reliably when buffers are released from worker threads") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  constexpr std::uint64_t k_pool_size = 2U;
  constexpr std::uint32_t k_workers = 4U;
  constexpr std::uint32_t k_total_items = 5000U;

  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64U, k_pool_size);
  REQUIRE(pool_result.has_value());
  auto& pool = *pool_result;

  struct WorkItem {
    dojio::RegisteredBuffer buffer;
    std::uint32_t seq = 0U;
  };

  std::mutex mtx;
  std::condition_variable cv;
  std::deque<WorkItem> queue;
  bool done = false;
  std::atomic<std::uint32_t> completed_workers{0U};
  std::atomic<std::uint32_t> mismatches{0U};

  std::vector<std::thread> workers;
  workers.reserve(k_workers);
  for (std::uint32_t w = 0U; w < k_workers; ++w) {
    workers.emplace_back([&] {
      while (true) {
        WorkItem item{};
        {
          std::unique_lock<std::mutex> lock(mtx);
          cv.wait(lock, [&] { return !queue.empty() || done; });
          if (queue.empty()) {
            return;
          }
          item = std::move(queue.front());
          queue.pop_front();
        }
        std::uint32_t recorded = 0U;
        if (item.buffer.size() == sizeof(recorded)) {
          std::memcpy(&recorded, item.buffer.data(), sizeof(recorded));
        }
        if (recorded != item.seq) {
          mismatches.fetch_add(1U, std::memory_order_relaxed);
        }
        completed_workers.fetch_add(1U, std::memory_order_relaxed);
        // item.buffer is destroyed here on the worker thread, waking any parked waiter
      }
    });
  }

  std::uint32_t scheduled = 0U;
  std::uint32_t delivered = 0U;
  std::uint32_t pending = 0U;
  bool in_schedule = false;
  constexpr std::uint32_t k_max_pending = 4U;

  auto schedule_next = [&](auto& self) -> void {
    if (in_schedule) {
      return;
    }
    in_schedule = true;
    while (scheduled < k_total_items && pending < k_max_pending) {
      scheduled += 1U;
      pending += 1U;
      const std::uint32_t seq = scheduled;
      pool.borrow_with_continuation(*engine,
                                    [&, seq](dojio::RingEngine& r, dojio::Result<dojio::RegisteredBuffer> res) {
                                      REQUIRE(res.has_value());
                                      pending -= 1U;
                                      delivered += 1U;
                                      dojio::RegisteredBuffer buf = std::move(res).value();
                                      buf.append(std::as_bytes(std::span<const std::uint32_t, 1>(&seq, 1U)));
                                      {
                                        std::lock_guard<std::mutex> lock(mtx);
                                        queue.push_back(WorkItem{std::move(buf), seq});
                                      }
                                      cv.notify_one();
                                      if (delivered == k_total_items) {
                                        r.request_stop();
                                      } else {
                                        self(self);
                                      }
                                    });
    }
    in_schedule = false;
  };

  schedule_next(schedule_next);
  if (delivered < k_total_items) {
    engine->process(dojio::RingEngine::ProcessMode::Forever);
  }

  {
    std::lock_guard<std::mutex> lock(mtx);
    done = true;
  }
  cv.notify_all();
  for (auto& worker : workers) {
    worker.join();
  }

  CHECK(delivered == k_total_items);
  CHECK(completed_workers.load() == k_total_items);
  CHECK(mismatches.load() == 0U);
  CHECK(pool.active_count() == 0U);
  CHECK(pool.available() == k_pool_size);
}

TEST_CASE("RegisteredMemoryPool destruction waits for concurrent worker releases to finish") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();

  for (std::int32_t round = 0; round < 50; ++round) {
    std::vector<std::thread> workers;
    workers.reserve(4U);
    {
      auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), 64U, 4U);
      REQUIRE(pool_result.has_value());
      // On even rounds, arm the waiter path once so k_waiters_armed_bit is set and
      // release() exercises the tracked notify_one_waiter() + in_flight_releases_ path.
      if (round % 2 == 0) {
        std::vector<dojio::RegisteredBuffer> drain;
        drain.reserve(4U);
        for (std::int32_t j = 0; j < 4; ++j) {
          drain.push_back(borrow_or_fail(*pool_result));
        }
        bool got = false;
        const dojio::OperationId id = pool_result->borrow_with_continuation(
            *engine, [&got](dojio::RingEngine&, dojio::Result<dojio::RegisteredBuffer> res) {
              REQUIRE(res.has_value());
              got = true;
            });
        REQUIRE(id != dojio::k_invalid_operation_id);
        drain.clear();
        engine->process(dojio::RingEngine::ProcessMode::Batch);
        REQUIRE(got);
      }
      for (std::int32_t w = 0; w < 4; ++w) {
        dojio::RegisteredBuffer buf = borrow_or_fail(*pool_result);
        workers.emplace_back([b = std::move(buf)]() mutable {
          // Drop buffer on worker thread immediately
          b = dojio::RegisteredBuffer{};
        });
      }
      // Wait until all buffers show up as available (racing with worker's trailing release() code!)
      while (pool_result->available() < 4U) {
        std::this_thread::yield();
      }
      // Destroy pool immediately at scope exit while worker threads may still be exiting release()
    }
    for (auto& t : workers) {
      t.join();
    }
  }
}

#endif // defined(__linux__)
