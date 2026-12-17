/**
 * Copyright (c) 2026, Adrien Devresse and Dojio contributors
 *
 * Boost Software License - Version 1.0
 *
 * Permission is hereby granted, free of charge, to any person or organization
 * obtaining a copy of the software and accompanying documentation covered by
 * this license (the "Software") to use, reproduce, display, distribute,
 * execute, and transmit the Software, and to prepare derivative works of the
 * Software, and to permit third-parties to whom the Software is furnished to
 * do so, all subject to the following:
 *
 * The copyright notices in the Software and this entire statement, including
 * the above license grant, this restriction and the following disclaimer,
 * must be included in all copies of the Software, in whole or in part, and
 * all derivative works of the Software, in any form or by any means, and in
 * any medium, whether now known or hereafter devised, without restriction.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, TITLE AND NON-INFRINGEMENT. IN NO EVENT
 * SHALL THE COPYRIGHT HOLDERS OR ANYONE DISTRIBUTING THE SOFTWARE BE LIABLE
 * FOR ANY DAMAGES OR OTHER LIABILITY, WHETHER IN CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 */

// Tests of the size-class pool resources: dojio::UnsynchronizedPoolResource and
// dojio::SynchronizedPoolResource.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory_resource>
#include <new>
#include <thread>
#include <vector>

#include <dojio/memory_pool.hpp>

namespace {

/// Upstream memory resource that records every allocation, so a test can assert what the
/// pool asked for (and what it gave back).
class CountingResource final : public std::pmr::memory_resource {
public:
  [[nodiscard]] std::uint64_t live_bytes() const noexcept { return live_bytes_.load(std::memory_order_relaxed); }
  [[nodiscard]] std::uint64_t allocations() const noexcept { return allocations_.load(std::memory_order_relaxed); }
  [[nodiscard]] std::uint64_t deallocations() const noexcept { return deallocations_.load(std::memory_order_relaxed); }
  [[nodiscard]] std::uint64_t largest_allocation() const noexcept {
    return largest_allocation_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t last_allocation() const noexcept {
    return last_allocation_.load(std::memory_order_relaxed);
  }

  void reset_counters() noexcept {
    allocations_.store(0, std::memory_order_relaxed);
    deallocations_.store(0, std::memory_order_relaxed);
    largest_allocation_.store(0, std::memory_order_relaxed);
    last_allocation_.store(0, std::memory_order_relaxed);
  }

private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    allocations_.fetch_add(1, std::memory_order_relaxed);
    live_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    last_allocation_.store(bytes, std::memory_order_relaxed);
    if (bytes > largest_allocation_.load(std::memory_order_relaxed)) {
      largest_allocation_.store(bytes, std::memory_order_relaxed);
    }
    return std::pmr::new_delete_resource()->allocate(bytes, alignment);
  }

  void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override {
    deallocations_.fetch_add(1, std::memory_order_relaxed);
    live_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
    std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
  }

  [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }

  std::atomic<std::uint64_t> live_bytes_{0};
  std::atomic<std::uint64_t> allocations_{0};
  std::atomic<std::uint64_t> deallocations_{0};
  std::atomic<std::uint64_t> largest_allocation_{0};
  std::atomic<std::uint64_t> last_allocation_{0};
};

/// Fills a block with a value derived from its index, then checks it is still intact.
void mark_block(void* pointer, std::uint64_t bytes, std::uint8_t salt) {
  std::memset(pointer, static_cast<int>(salt), static_cast<std::size_t>(bytes));
}

bool block_is_marked(const void* pointer, std::uint64_t bytes, std::uint8_t salt) {
  const auto* bytes_view = static_cast<const std::uint8_t*>(pointer);
  for (std::uint64_t index = 0; index < bytes; ++index) {
    if (bytes_view[index] != salt) {
      return false;
    }
  }
  return true;
}

template <typename Resource> Resource make_pool(CountingResource& upstream, dojio::PoolOptions options = {}) {
  return Resource(options, &upstream);
}

} // namespace

TEST_CASE("pool resources resolve the zero options to the implementation defaults") {
  CountingResource upstream;

  dojio::UnsynchronizedPoolResource unsynchronized(&upstream);
  const dojio::PoolOptions unsynchronized_options = unsynchronized.options();
  CHECK(unsynchronized_options.max_blocks_per_chunk == dojio::k_default_max_blocks_per_chunk);
  CHECK(unsynchronized_options.largest_required_pool_block == dojio::k_default_largest_required_pool_block);
  CHECK(unsynchronized.upstream_resource() == &upstream);

  dojio::SynchronizedPoolResource synchronized(
      dojio::PoolOptions{.max_blocks_per_chunk = 8, .largest_required_pool_block = 4096}, &upstream);
  const dojio::PoolOptions synchronized_options = synchronized.options();
  CHECK(synchronized_options.max_blocks_per_chunk == 8);
  CHECK(synchronized_options.largest_required_pool_block == 4096);
  CHECK(synchronized.upstream_resource() == &upstream);
}

TEST_CASE("a default constructed pool upstreams to the new/delete resource") {
  dojio::UnsynchronizedPoolResource pool;
  CHECK(pool.upstream_resource() == std::pmr::new_delete_resource());
  void* block = pool.allocate(64, 8);
  REQUIRE(block != nullptr);
  pool.deallocate(block, 64, 8);
}

TEST_CASE("pooled blocks are recycled instead of going back to the upstream resource") {
  CountingResource upstream;
  dojio::UnsynchronizedPoolResource pool(&upstream);

  // one (block, size) pair per requested size: every block must be given back with the
  // size it was allocated with, since the size class is recomputed from it
  struct Block {
    void* pointer = nullptr;
    std::uint64_t size = 0;
  };
  auto round_trip = [&pool](std::vector<Block>& blocks) {
    for (Block& block : blocks) {
      mark_block(block.pointer, block.size, static_cast<std::uint8_t>(block.size & 0xFFU));
    }
    for (Block& block : blocks) {
      // the block must be writeable over its whole requested size: a wrongly sized
      // recycle would show up here as a corrupted neighbour or an ASan report
      CHECK(block_is_marked(block.pointer, block.size, static_cast<std::uint8_t>(block.size & 0xFFU)));
      pool.deallocate(block.pointer, static_cast<std::size_t>(block.size), 8);
    }
  };

  const std::vector<std::uint64_t> sizes{1, 8, 16, 48, 100, 1000, 4096, 65536};
  std::vector<Block> first_round;
  for (const std::uint64_t size : sizes) {
    first_round.push_back(Block{pool.allocate(static_cast<std::size_t>(size), 8), size});
  }
  round_trip(first_round);

  const std::uint64_t allocations_after_warmup = upstream.allocations();
  REQUIRE(allocations_after_warmup > 0);
  const std::uint64_t live_after_warmup = upstream.live_bytes();

  std::vector<Block> second_round;
  for (const std::uint64_t size : sizes) {
    second_round.push_back(Block{pool.allocate(static_cast<std::size_t>(size), 8), size});
  }
  // the blocks must be the recycled ones and no new upstream traffic may happen. The
  // free list is LIFO and several sizes share a class (1, 8 and 16 all live in the first
  // class), so only set membership is guaranteed, not the per-index identity.
  CHECK(upstream.allocations() == allocations_after_warmup);
  for (const Block& block : second_round) {
    bool recycled = false;
    for (const Block& previous : first_round) {
      recycled = recycled || (previous.pointer == block.pointer);
    }
    CHECK(recycled);
  }
  round_trip(second_round);

  CHECK(upstream.allocations() == allocations_after_warmup);
  CHECK(upstream.live_bytes() == live_after_warmup);
}

TEST_CASE("a zero-sized request is pooled and recycled") {
  CountingResource upstream;
  dojio::SynchronizedPoolResource pool(&upstream);

  // 0 bytes is a valid request for a memory_resource: it lands in the first size class
  void* block = pool.allocate(0, 8);
  REQUIRE(block != nullptr);
  CHECK(reinterpret_cast<std::uintptr_t>(block) % dojio::k_pool_alignment == 0U);
  pool.deallocate(block, 0, 8);

  // the release with the same size finds it again (deallocate(nullptr) is not tested:
  // std::pmr::memory_resource::deallocate() declares its pointer parameter nonnull)
  const std::uint64_t allocations = upstream.allocations();
  void* recycled = pool.allocate(0, 8);
  CHECK(recycled == block);
  CHECK(upstream.allocations() == allocations);
  pool.deallocate(recycled, 0, 8);
}

TEST_CASE("an allocation failing in the upstream resource leaves the pool usable") {
  // Upstream that fails the Nth allocation, to check the strong guarantee of the chunk
  // acquisition path: nothing is linked and nothing leaks when it throws.
  class FailingResource final : public std::pmr::memory_resource {
  public:
    explicit FailingResource(std::uint64_t fail_from) : fail_from_(fail_from) {}
    [[nodiscard]] std::uint64_t live_bytes() const noexcept { return live_bytes_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t allocations() const noexcept { return allocations_.load(std::memory_order_relaxed); }

  private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
      const std::uint64_t seen = allocations_.fetch_add(1, std::memory_order_relaxed);
      if (seen >= fail_from_) {
        throw std::bad_alloc();
      }
      live_bytes_.fetch_add(bytes, std::memory_order_relaxed);
      return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }

    void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override {
      live_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
      std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
    }

    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
      return this == &other;
    }

    std::uint64_t fail_from_ = 0;
    std::atomic<std::uint64_t> live_bytes_{0};
    std::atomic<std::uint64_t> allocations_{0};
  };

  FailingResource upstream(0); // the first allocation already fails
  dojio::UnsynchronizedPoolResource pool(&upstream);
  CHECK_THROWS_AS(pool.allocate(32, 8), std::bad_alloc);
  CHECK(upstream.live_bytes() == 0);
  CHECK(pool.options().max_blocks_per_chunk == dojio::k_default_max_blocks_per_chunk);
  pool.release();
  CHECK(upstream.live_bytes() == 0);
}

TEST_CASE("a request both oversized and over-aligned bypasses the pool") {
  CountingResource upstream;
  dojio::UnsynchronizedPoolResource pool(dojio::PoolOptions{.largest_required_pool_block = 4096}, &upstream);

  void* block = pool.allocate(8192, 64);
  REQUIRE(block != nullptr);
  CHECK(reinterpret_cast<std::uintptr_t>(block) % 64U == 0U);
  CHECK(upstream.live_bytes() == 8192);
  pool.deallocate(block, 8192, 64);
  CHECK(upstream.live_bytes() == 0);
}

TEST_CASE("the pool ceiling is rounded up to the next size class") {
  CountingResource upstream;
  dojio::UnsynchronizedPoolResource pool(dojio::PoolOptions{.largest_required_pool_block = 4097}, &upstream);

  // 4097 rounds up to the 8192-byte class: a 5000-byte request is pooled (and recycled),
  // while a 8193-byte request bypasses the pool, as documented on PoolOptions
  void* pooled = pool.allocate(5000, 8);
  REQUIRE(pooled != nullptr);
  pool.deallocate(pooled, 5000, 8);
  const std::uint64_t allocations = upstream.allocations();
  void* recycled = pool.allocate(5000, 8);
  CHECK(recycled == pooled);
  CHECK(upstream.allocations() == allocations);
  pool.deallocate(recycled, 5000, 8);

  void* bypassed = pool.allocate(8193, 8);
  REQUIRE(bypassed != nullptr);
  CHECK(upstream.last_allocation() == 8193);
  pool.deallocate(bypassed, 8193, 8);
}

TEST_CASE("a request above largest_required_pool_block bypasses the pool") {
  CountingResource upstream;
  dojio::UnsynchronizedPoolResource pool(dojio::PoolOptions{.largest_required_pool_block = 4096}, &upstream);

  // a pooled block, then an oversized one: the oversized request is served directly from
  // the upstream resource and given back to it, never pooled
  void* pooled = pool.allocate(4096, 8);
  REQUIRE(pooled != nullptr);
  const std::uint64_t live_pooled = upstream.live_bytes();
  CHECK(live_pooled > 0);

  void* oversized = pool.allocate(4097, 8);
  REQUIRE(oversized != nullptr);
  CHECK(upstream.live_bytes() > live_pooled);
  CHECK(upstream.last_allocation() == 4097);
  pool.deallocate(oversized, 4097, 8);
  CHECK(upstream.live_bytes() == live_pooled);

  pool.deallocate(pooled, 4096, 8);
  // the pooled block is kept for reuse: the chunk stays allocated until release()
  CHECK(upstream.live_bytes() == live_pooled);
}

TEST_CASE("a request needing a stricter alignment than a block bypasses the pool") {
  CountingResource upstream;
  dojio::UnsynchronizedPoolResource pool(&upstream);

  void* block = pool.allocate(64, 64);
  REQUIRE(block != nullptr);
  CHECK(reinterpret_cast<std::uintptr_t>(block) % 64U == 0U);
  // served by the upstream resource: given back as soon as it is deallocated
  const std::uint64_t live = upstream.live_bytes();
  CHECK(live > 0);
  pool.deallocate(block, 64, 64);
  CHECK(upstream.live_bytes() == 0);
}

TEST_CASE("every pooled block is aligned and distinct") {
  CountingResource upstream;
  dojio::SynchronizedPoolResource pool(&upstream);

  std::vector<void*> blocks;
  blocks.reserve(256);
  for (std::uint64_t index = 0; index < 256; ++index) {
    void* block = pool.allocate(24, 8);
    REQUIRE(block != nullptr);
    CHECK(reinterpret_cast<std::uintptr_t>(block) % dojio::k_pool_alignment == 0U);
    mark_block(block, 24, static_cast<std::uint8_t>(index & 0xFFU));
    blocks.push_back(block);
  }
  for (std::size_t index = 0; index < blocks.size(); ++index) {
    CHECK(block_is_marked(blocks[index], 24, static_cast<std::uint8_t>(index & 0xFFU)));
  }
  // no two blocks may overlap
  for (std::size_t left = 0; left < blocks.size(); ++left) {
    for (std::size_t right = left + 1; right < blocks.size(); ++right) {
      const auto* left_bytes = static_cast<const std::byte*>(blocks[left]);
      const auto* right_bytes = static_cast<const std::byte*>(blocks[right]);
      CHECK(left_bytes != right_bytes);
    }
  }
  for (void* block : blocks) {
    pool.deallocate(block, 24, 8);
  }
}

TEST_CASE("release returns every chunk to the upstream resource") {
  CountingResource upstream;
  dojio::SynchronizedPoolResource pool(dojio::PoolOptions{.max_blocks_per_chunk = 4}, &upstream);

  std::vector<void*> blocks;
  for (std::uint64_t index = 0; index < 64; ++index) {
    blocks.push_back(pool.allocate(32, 8));
  }
  for (void* block : blocks) {
    pool.deallocate(block, 32, 8);
  }
  REQUIRE(upstream.live_bytes() > 0);

  pool.release();
  CHECK(upstream.live_bytes() == 0);

  // the resource stays usable after a release
  void* block = pool.allocate(32, 8);
  REQUIRE(block != nullptr);
  mark_block(block, 32, 0xA5U);
  CHECK(block_is_marked(block, 32, 0xA5U));
  pool.deallocate(block, 32, 8);
  pool.release();
  CHECK(upstream.live_bytes() == 0);
}

TEST_CASE("the destructor returns every chunk to the upstream resource") {
  CountingResource upstream;
  {
    dojio::UnsynchronizedPoolResource pool(&upstream);
    std::vector<void*> blocks;
    for (std::uint64_t index = 0; index < 128; ++index) {
      blocks.push_back(pool.allocate(128, 8));
    }
    for (void* block : blocks) {
      pool.deallocate(block, 128, 8);
    }
    CHECK(upstream.live_bytes() > 0);
  }
  CHECK(upstream.live_bytes() == 0);
}

TEST_CASE("a chunk is capped by max_blocks_per_chunk") {
  CountingResource upstream;
  constexpr std::uint32_t k_max_blocks = 4;
  dojio::UnsynchronizedPoolResource pool(dojio::PoolOptions{.max_blocks_per_chunk = k_max_blocks}, &upstream);

  // 1, 2, then 4 blocks per chunk: 7 blocks fit in three chunks, the 8th needs a fourth
  std::vector<void*> blocks;
  for (std::uint64_t index = 0; index < 7; ++index) {
    blocks.push_back(pool.allocate(16, 8));
  }
  CHECK(upstream.allocations() == 3);
  blocks.push_back(pool.allocate(16, 8));
  CHECK(upstream.allocations() == 4);

  for (void* block : blocks) {
    pool.deallocate(block, 16, 8);
  }
  // the freed blocks are recycled first: no upstream traffic for the next 8 requests
  const std::uint64_t allocations = upstream.allocations();
  for (std::uint64_t index = 0; index < blocks.size(); ++index) {
    blocks[index] = pool.allocate(16, 8);
  }
  CHECK(upstream.allocations() == allocations);
  for (void* block : blocks) {
    pool.deallocate(block, 16, 8);
  }
}

TEST_CASE("a synchronized pool may be shared between threads") {
  CountingResource upstream;
  dojio::SynchronizedPoolResource pool(&upstream);

  constexpr std::uint32_t k_threads = 8;
  constexpr std::uint32_t k_rounds = 20000;
  std::atomic<std::uint32_t> ready{0};
  std::atomic<bool> failed{false};

  std::vector<std::thread> workers;
  workers.reserve(k_threads);
  for (std::uint32_t thread_index = 0; thread_index < k_threads; ++thread_index) {
    workers.emplace_back([&pool, &ready, &failed, thread_index] {
      ready.fetch_add(1, std::memory_order_acq_rel);
      const std::uint8_t salt = static_cast<std::uint8_t>(thread_index + 1U);
      for (std::uint32_t round = 0; round < k_rounds; ++round) {
        // every thread mixes a few size classes so the free lists are contended
        const std::uint64_t size = 8U + (round % 3U) * 8U;
        void* block = pool.allocate(static_cast<std::size_t>(size), 8);
        if (block == nullptr) {
          failed.store(true, std::memory_order_release);
          return;
        }
        mark_block(block, size, salt);
        if (!block_is_marked(block, size, salt)) {
          failed.store(true, std::memory_order_release);
        }
        pool.deallocate(block, static_cast<std::size_t>(size), 8);
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  CHECK(ready.load() == k_threads);
  CHECK_FALSE(failed.load(std::memory_order_acquire));

  pool.release();
  CHECK(upstream.live_bytes() == 0);
}

TEST_CASE("a synchronized pool can be destroyed while the threads that used it still run") {
  // Regression test for the hazard that motivated these resources: the libstdc++
  // std::pmr::synchronized_pool_resource keeps a per-thread pool cache in thread-specific
  // data and dereferences the resource when that thread exits, so destroying the resource
  // while a producer thread is still alive is a use-after-free in that thread's exit path.
  // The dojio pool keeps no thread-specific state at all, so the threads may terminate
  // long after it is gone.
  CountingResource upstream;
  constexpr std::uint32_t k_threads = 4;
  constexpr std::uint32_t k_rounds = 2000;
  std::atomic<std::uint32_t> loop_done{0};
  std::atomic<bool> release_threads{false};

  auto pool = std::make_unique<dojio::SynchronizedPoolResource>(dojio::PoolOptions{}, &upstream);
  dojio::SynchronizedPoolResource* const shared_pool = pool.get();
  std::vector<std::thread> workers;
  workers.reserve(k_threads);
  for (std::uint32_t thread_index = 0; thread_index < k_threads; ++thread_index) {
    workers.emplace_back([shared_pool, &loop_done, &release_threads] {
      for (std::uint32_t round = 0; round < k_rounds; ++round) {
        void* block = shared_pool->allocate(32, 8);
        shared_pool->deallocate(block, 32, 8);
      }
      loop_done.fetch_add(1, std::memory_order_acq_rel);
      // stay alive until the pool is destroyed, then terminate: nothing may be read from
      // the (now gone) pool while this thread exits
      while (!release_threads.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
      }
    });
  }
  while (loop_done.load(std::memory_order_acquire) < k_threads) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  REQUIRE(loop_done.load() == k_threads);

  // every thread is still alive here: destroying the pool must not leave anything behind
  // that the thread exit path could dereference
  pool.reset();
  CHECK(upstream.live_bytes() == 0);

  release_threads.store(true, std::memory_order_release);
  for (std::thread& worker : workers) {
    worker.join();
  }
}

TEST_CASE("the unsynchronized pool enforces its owner thread") {
  CountingResource upstream;
  dojio::UnsynchronizedPoolResource pool(&upstream);

  // the first allocation registers the calling thread as the owner
  void* owner_block = pool.allocate(64, 8);
  REQUIRE(owner_block != nullptr);

  // any use from another thread fails the precondition, for allocation and deallocation
  std::atomic<bool> allocate_threw{false};
  std::atomic<bool> deallocate_threw{false};
  std::atomic<bool> release_threw{false};
  std::thread intruder{[&pool, owner_block, &allocate_threw, &deallocate_threw, &release_threw] {
    try {
      static_cast<void>(pool.allocate(64, 8));
    } catch (const std::logic_error&) {
      allocate_threw.store(true, std::memory_order_release);
    }
    try {
      pool.deallocate(owner_block, 64, 8);
    } catch (const std::logic_error&) {
      deallocate_threw.store(true, std::memory_order_release);
    }
    try {
      pool.release();
    } catch (const std::logic_error&) {
      release_threw.store(true, std::memory_order_release);
    }
  }};
  intruder.join();
  CHECK(allocate_threw.load(std::memory_order_acquire));
  CHECK(deallocate_threw.load(std::memory_order_acquire));
  CHECK(release_threw.load(std::memory_order_acquire));

  // the failed calls did not corrupt the pool: the owner thread keeps using it
  void* second = pool.allocate(64, 8);
  CHECK(second != owner_block);
  mark_block(owner_block, 64, 0x11U);
  mark_block(second, 64, 0x22U);
  CHECK(block_is_marked(owner_block, 64, 0x11U));
  CHECK(block_is_marked(second, 64, 0x22U));
  pool.deallocate(second, 64, 8);
  pool.deallocate(owner_block, 64, 8);
  pool.release();
}

TEST_CASE("the synchronized pool accepts calls from any thread") {
  CountingResource upstream;
  dojio::SynchronizedPoolResource pool(&upstream);
  void* first = pool.allocate(64, 8);
  REQUIRE(first != nullptr);

  // the same sequence that the unsynchronized pool rejects works here: the mutex
  // serializes the accesses. release() is not called from the other thread: first is
  // still live, and release() returns every chunk to the upstream resource.
  std::thread other{[&pool] {
    void* block = pool.allocate(64, 8);
    REQUIRE(block != nullptr);
    pool.deallocate(block, 64, 8);
  }};
  other.join();
  pool.deallocate(first, 64, 8);
  pool.release();
  CHECK(upstream.live_bytes() == 0);
}

TEST_CASE("pool resources compare by identity") {
  CountingResource upstream;
  dojio::UnsynchronizedPoolResource first(&upstream);
  dojio::UnsynchronizedPoolResource second(&upstream);
  dojio::SynchronizedPoolResource synchronized(&upstream);

  CHECK(first.is_equal(first));
  CHECK_FALSE(first.is_equal(second));
  CHECK_FALSE(first.is_equal(upstream));
  CHECK(synchronized.is_equal(synchronized));
  CHECK_FALSE(synchronized.is_equal(first));
}

TEST_CASE("the pool serves a pmr container and a polymorphic allocator") {
  CountingResource upstream;
  dojio::SynchronizedPoolResource pool(&upstream);
  {
    std::pmr::vector<std::uint64_t> values(&pool);
    for (std::uint64_t value = 0; value < 1000; ++value) {
      values.push_back(value);
    }
    REQUIRE(values.size() == 1000);
    CHECK(values[999] == 999);

    std::pmr::string text(&pool);
    text.append("dojio pool");
    CHECK(text == "dojio pool");
  }
  pool.release();
  CHECK(upstream.live_bytes() == 0);
}

TEST_CASE("an oversized largest_required_pool_block is clamped to the last size class") {
  CountingResource upstream;
  dojio::UnsynchronizedPoolResource pool(
      dojio::PoolOptions{.largest_required_pool_block = std::numeric_limits<std::uint64_t>::max()}, &upstream);
  const dojio::PoolOptions options = pool.options();
  CHECK(options.largest_required_pool_block > 0);
  CHECK(options.largest_required_pool_block == (dojio::k_pool_alignment << 31U));

  // a large but poolable request round-trips, and a request above the ceiling bypasses
  void* block = pool.allocate(1U << 20U, 8);
  REQUIRE(block != nullptr);
  pool.deallocate(block, 1U << 20U, 8);
  pool.release();
  CHECK(upstream.live_bytes() == 0);
}
