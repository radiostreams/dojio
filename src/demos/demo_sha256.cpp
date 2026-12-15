// demo_sha256: asynchronous recursive SHA-256 checksum of a directory tree.
//
// The traversal runs on a dojio::RingEngine (opendir + readdir_recursive), every regular
// file is opened and read asynchronously with io_uring fixed-buffer reads
// (IORING_OP_READ_FIXED via dojio::RegisteredMemoryPool, with a heap fallback when
// fixed-buffer registration is unavailable), and the bytes are hashed by a
// dojio::MultiActor pool: each 1 MiB chunk is offloaded to the actor, the workers update
// the file's running SHA-256 state, and the engine pipelines read-ahead chunks for the
// same file and other files concurrently. No file is ever fully loaded: the content is
// streamed chunk by chunk, so files larger than the available memory are supported. The
// SHA-256 implementation itself is the header-only constexpr one in sha256.hpp (with
// runtime hardware SHA-2 acceleration where supported).
//
// The in-flight budget is a dojio::Limiter (see <dojio/limiter.hpp>): one slot is taken
// per file before its open and released after its close, so at most 2 *
// hardware_concurrency files are open at once. The chunk buffer pool is bounded to
// 2 * max_in_flight buffers (1 MiB each): every active file is guaranteed at least one
// buffer (no starvation), double-buffers I/O against hashing under full concurrency, and
// scales up to multi-chunk read-ahead when only a few large files remain in flight.
// When the file budget is exhausted the recursive traversal is paused by moving its
// RecursiveDirHandle out of the callback; it is resumed as soon as a file finishes. The
// entry being delivered when the walk paused is re-delivered on resume, so no file is
// skipped. File state slots are recycled on close so memory stays O(max_in_flight)
// regardless of directory size.
//
// Symlinks encountered during the walk are not hashed: the traversal only reports regular
// entries and every file open uses O_NOFOLLOW, so a symlink entry is skipped and a
// last-component symlink substituted by a race fails with ELOOP. This is best effort, not
// a security guarantee: a symlink passed as the root (or an ancestor component of the
// root) is still resolved by the kernel.
//
// The I/O and hash metrics (bytes read, summed pread latency, summed hash time) live in
// an AtomicSharedValue<Metrics> with atomic counters, because the engine thread measures
// the reads and the worker threads measure the hashes. The performance report (I/O MiB/s,
// hash MiB/s, wall-clock throughput) goes to stderr, so stdout stays machine-readable.
//
// Output: one "path checksum" line per successfully hashed file on stdout. Errors and
// the final performance report go to stderr, so stdout stays machine-readable.
//
// usage: demo_sha256 [OPTIONS] [PATH]
//   -j, --jobs N    maximum number of checksum worker threads (default: all cores)
//   -h, --help      print this help and exit

#include "sha256.hpp"

#include <fcntl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio> // for stderr
#include <limits>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <cxxopts.hpp>
#include <fmt/format.h>

#include <dojio/dojio.hpp>

namespace {

/// Size of one streamed chunk: 1 MiB.
inline constexpr std::uint64_t k_chunk_size = 1024ULL * 1024ULL;

/// Maximum number of concurrent read-ahead chunks per large file (when pool buffers are
/// available). Keeps NVMe queue depth saturated even during a single-file tail.
inline constexpr std::uint32_t k_max_file_readahead = 8U;

/// Maximum number of contiguous ready chunks batched into a single MultiActor task.
/// Amortizes mailbox and wakeup overhead across multi-megabyte stretches of large files.
inline constexpr std::uint32_t k_max_batch_chunks = 4U;

/// Chunks at or below this size (16 KiB, ~6 us with hardware SHA-2) are hashed inline on
/// the engine thread when ready in order, avoiding a ~20 us cross-thread mailbox and
/// eventfd round-trip on directories full of tiny files. Larger chunks always offload to
/// the MultiActor worker pool.
inline constexpr std::uint64_t k_inline_hash_threshold = 16ULL * 1024ULL;

/// A 1 MiB chunk buffer: either a zero-copy io_uring RegisteredBuffer or a heap vector
/// fallback when fixed-buffer registration is not available.
struct OwnedBuffer {
  dojio::RegisteredBuffer fixed;
  std::vector<std::byte> fallback;

  [[nodiscard]] const std::byte* data() const noexcept {
    return static_cast<bool>(fixed) ? fixed.data() : fallback.data();
  }

  [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(fixed) || !fallback.empty(); }
};

/// One contiguous chunk slice inside a batched ChunkTask.
struct ChunkSlice {
  std::uint32_t buf_slot = 0;
  const std::byte* data = nullptr;
  std::uint64_t size = 0;
};

/// One batch of contiguous chunks handed to the actor: the file slot, up to
/// k_max_batch_chunks buffer slices (owned on the RingEngine thread), and the running
/// SHA-256 state.
struct ChunkTask {
  std::uint32_t file_slot = 0;
  std::uint32_t count = 0;
  std::array<ChunkSlice, k_max_batch_chunks> slices{};
  sha256::Sha256 sha;
};

/// One hashed batch returned by the actor: the updated SHA-256 state and the buffer slots
/// to recycle on the RingEngine thread.
struct ChunkDone {
  std::uint32_t file_slot = 0;
  std::uint32_t count = 0;
  std::array<std::uint32_t, k_max_batch_chunks> buf_slots{};
  std::uint64_t total_size = 0;
  sha256::Sha256 sha;
};

/// I/O and hashing metrics, shared by the engine thread (reads) and the actor workers
/// (hashes). AtomicSharedValue makes the handle thread safe; every field is an atomic
/// counter updated from several threads.
struct Metrics {
  std::atomic<std::uint64_t> bytes_read{0};
  std::atomic<std::uint64_t> io_operations{0};
  std::atomic<std::uint64_t> io_nanoseconds{0};
  std::atomic<std::uint64_t> hash_bytes{0};
  std::atomic<std::uint64_t> hash_operations{0};
  std::atomic<std::uint64_t> hash_nanoseconds{0};
};

using MetricsValue = dojio::AtomicSharedValue<Metrics>;

/// Conversion of bytes and a summed duration into MiB/s (0 when no time was measured).
[[nodiscard]] double mebibytes_per_second(std::uint64_t bytes, std::uint64_t nanoseconds) noexcept {
  if (nanoseconds == 0) {
    return 0.0;
  }
  const double mebibytes = static_cast<double>(bytes) / (1024.0 * 1024.0);
  const double seconds = static_cast<double>(nanoseconds) / 1.0e9;
  return mebibytes / seconds;
}

/// Number of MiB in a byte count.
[[nodiscard]] double to_mebibytes(std::uint64_t bytes) noexcept {
  return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

/// A completed read waiting to be hashed in offset order on the RingEngine thread.
struct ReadyChunk {
  std::uint64_t offset = 0;
  std::uint64_t size = 0;
  OwnedBuffer buffer;
};

/// Bit positions for FileSlot::flags.
namespace file_flag {
inline constexpr std::size_t k_hash_in_flight = 0;
inline constexpr std::size_t k_failed = 1;
inline constexpr std::size_t k_closing = 2;
inline constexpr std::size_t k_multi_chunk = 3;
inline constexpr std::size_t k_count = 4;
} // namespace file_flag

/// Per-file streaming state (lives strictly on the RingEngine thread, recycled on close).
struct FileSlot {
  void reset(std::string file_path) {
    path = std::move(file_path);
    fd = dojio::FileDescriptor{};
    sha = sha256::Sha256{};
    next_read_offset = 0;
    next_hash_offset = 0;
    eof_offset = std::numeric_limits<std::uint64_t>::max();
    reads_in_flight = 0;
    buffers_held = 0;
    ready_chunks.clear();
    flags.reset();
  }

  std::string path;
  dojio::FileDescriptor fd;
  sha256::Sha256 sha;
  std::uint64_t next_read_offset = 0;
  std::uint64_t next_hash_offset = 0;
  std::uint64_t eof_offset = std::numeric_limits<std::uint64_t>::max();
  std::uint32_t reads_in_flight = 0;
  std::uint32_t buffers_held = 0;
  std::vector<ReadyChunk> ready_chunks;
  std::bitset<file_flag::k_count> flags;
};

/// Bit positions for DemoState::flags.
namespace demo_flag {
inline constexpr std::size_t k_traversal_done = 0;
inline constexpr std::size_t k_had_error = 1;
inline constexpr std::size_t k_count = 2;
} // namespace demo_flag

/// State shared by the traversal and I/O callbacks. It is only accessed from the
/// RingEngine thread, so a SharedValue reference count is sufficient.
struct DemoState {
  DemoState(std::uint32_t max_in_flight_value, std::uint32_t pool_capacity_value,
            std::optional<dojio::RegisteredMemoryPool> fixed_pool_value, MetricsValue metrics_value,
            std::pmr::memory_resource* resource_value)
      : registered_pool(std::move(fixed_pool_value)),
        limiter(dojio::create_limiter(0, static_cast<std::int64_t>(max_in_flight_value), resource_value)),
        metrics(std::move(metrics_value)), max_in_flight(max_in_flight_value), pool_capacity(pool_capacity_value),
        resource(resource_value) {
    file_slots.resize(static_cast<std::size_t>(max_in_flight_value));
    free_file_slots.reserve(static_cast<std::size_t>(max_in_flight_value));
    for (std::uint32_t index = max_in_flight_value; index > 0; --index) {
      free_file_slots.push_back(index - 1U);
    }
    worker_buffers.resize(static_cast<std::size_t>(pool_capacity_value));
    free_worker_buf_slots.reserve(static_cast<std::size_t>(pool_capacity_value));
    for (std::uint32_t index = pool_capacity_value; index > 0; --index) {
      free_worker_buf_slots.push_back(index - 1U);
    }
    if (!registered_pool.has_value()) {
      free_fallback_buffers.reserve(static_cast<std::size_t>(pool_capacity_value));
    }
  }

  /// Declared BEFORE any member that may hold a RegisteredBuffer (file_slots,
  /// worker_buffers) so every borrowed buffer is returned before the pool is destroyed.
  std::optional<dojio::RegisteredMemoryPool> registered_pool;
  /// In-flight file counter: bounds the number of simultaneously open files.
  dojio::Limiter limiter;
  MetricsValue metrics;
  /// Fixed pool of recycled FileSlots (bounded to max_in_flight).
  std::vector<FileSlot> file_slots;
  std::vector<std::uint32_t> free_file_slots;
  /// Buffers currently lent to MultiActor workers for hashing (destroyed only on the
  /// RingEngine thread, so RegisteredBuffer never touches the pool from another thread).
  std::vector<OwnedBuffer> worker_buffers;
  std::vector<std::uint32_t> free_worker_buf_slots;
  /// Idle heap buffers used only when RegisteredMemoryPool is unavailable.
  std::vector<std::vector<std::byte>> free_fallback_buffers;
  /// Number of chunk buffers currently borrowed across reads, ready queues and workers.
  std::uint32_t active_buffers = 0;
  /// Peak number of chunk buffers simultaneously in use.
  std::uint32_t peak_buffers = 0;
  /// Number of open files currently holding at least one chunk buffer.
  std::uint32_t files_holding_buffers = 0;
  /// Files discovered but not fully hashed yet.
  std::uint64_t pending_files = 0;
  /// Number of files hashed successfully.
  std::uint64_t hashed_files = 0;
  /// Highest number of files simultaneously in flight.
  std::uint32_t peak_in_flight = 0;
  /// Maximum number of files in flight.
  std::uint32_t max_in_flight = 0;
  /// Maximum number of chunk buffers in the pool.
  std::uint32_t pool_capacity = 0;
  /// Status flags (traversal_done, had_error).
  std::bitset<demo_flag::k_count> flags;
  /// Root path and traversal options, kept so a paused walk can be resumed.
  std::string root;
  dojio::ReaddirRecursiveOptions list_options;
  /// Memory resource backing the recursive traversal.
  std::pmr::memory_resource* resource = nullptr;
  /// The walk paused when the in-flight budget was exhausted (invalid when running).
  dojio::RecursiveDirHandle paused_walk;
  /// The checksum worker pool.
  dojio::MultiActor<ChunkTask, ChunkDone>* actor = nullptr;
};

using DemoStateValue = dojio::SharedValue<DemoState>;

/// Number of buffers currently available to borrow.
[[nodiscard]] std::uint32_t available_buffers(const DemoState& state) noexcept {
  return state.pool_capacity - state.active_buffers;
}

/// Borrows one 1 MiB buffer for `file` if allowed by the zero-starvation pool budget.
/// Returns std::nullopt when no buffer can be granted right now.
[[nodiscard]] std::optional<OwnedBuffer> try_acquire_buffer(DemoState& state, FileSlot& file) {
  const std::uint32_t avail = available_buffers(state);
  if (avail == 0U) {
    return std::nullopt;
  }
  if (file.buffers_held > 0U) {
    // Keep at least one buffer reserved per remaining file slot so no newly opened file
    // can ever starve waiting for its first buffer.
    const std::uint32_t reserved = state.max_in_flight - state.files_holding_buffers;
    if (avail <= reserved) {
      return std::nullopt;
    }
  }

  OwnedBuffer buffer{};
  if (state.registered_pool.has_value()) {
    auto borrowed = state.registered_pool->borrow();
    if (!borrowed.has_value()) {
      return std::nullopt;
    }
    buffer.fixed = std::move(borrowed).value();
  } else {
    if (state.free_fallback_buffers.empty()) {
      buffer.fallback.resize(static_cast<std::size_t>(k_chunk_size));
    } else {
      buffer.fallback = std::move(state.free_fallback_buffers.back());
      state.free_fallback_buffers.pop_back();
    }
  }

  if (file.buffers_held == 0U) {
    state.files_holding_buffers += 1U;
  }
  file.buffers_held += 1U;
  state.active_buffers += 1U;
  if (state.active_buffers > state.peak_buffers) {
    state.peak_buffers = state.active_buffers;
  }
  return buffer;
}

/// Returns a 1 MiB buffer to the pool and updates `file`'s buffer accounting.
void release_buffer(DemoState& state, FileSlot& file, OwnedBuffer buffer) {
  if (!buffer.valid()) {
    return;
  }
  if (static_cast<bool>(buffer.fixed)) {
    buffer.fixed = dojio::RegisteredBuffer{};
  } else {
    state.free_fallback_buffers.push_back(std::move(buffer.fallback));
  }
  state.active_buffers -= 1U;
  file.buffers_held -= 1U;
  if (file.buffers_held == 0U) {
    state.files_holding_buffers -= 1U;
  }
}

/// Joins root and a relative directory entry name without producing a duplicate '/'.
[[nodiscard]] std::string join_root_path(std::string_view root, std::string_view relative) {
  std::string path;
  path.reserve(root.size() + relative.size() + 1U);
  path.append(root);
  if (!path.empty() && path.back() != '/') {
    path.push_back('/');
  }
  path.append(relative);
  return path;
}

void open_file(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot);
void drive_file(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot);
void maybe_finish(dojio::RingEngine& engine, DemoStateValue state);
void resume_traversal_if_paused(dojio::RingEngine& engine, DemoStateValue state);

/// Releases one in-flight file slot, resumes a paused traversal when a slot is free, and
/// runs the continuation the limiter unblocks. The counter is above min whenever a slot is
/// released, so the decrement runs inline.
void release_in_flight_slot(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot) {
  state->file_slots[static_cast<std::size_t>(file_slot)].path.clear();
  state->free_file_slots.push_back(file_slot);
  state->limiter.decrement_and_do(engine,
                                  [state](dojio::RingEngine& ring) { resume_traversal_if_paused(ring, state); });
}

/// Closes the file descriptor (asynchronously), releases the in-flight slot and accounts
/// for the finished file.
void close_and_finish(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot) {
  FileSlot& file = state->file_slots[static_cast<std::size_t>(file_slot)];
  if (!file.fd) {
    // the open failed before a descriptor was adopted: no close(2) to wait for
    state->pending_files -= 1;
    release_in_flight_slot(engine, state, file_slot);
    maybe_finish(engine, state);
    return;
  }
  const dojio::FileDescriptor fd = file.fd;
  file.fd = dojio::FileDescriptor{};
  engine.submit(dojio::close(fd), [state, file_slot](dojio::RingEngine& ring, auto /*closed*/) {
    state->pending_files -= 1;
    release_in_flight_slot(ring, state, file_slot);
    maybe_finish(ring, state);
  });
}

/// Submits one asynchronous pread (IORING_OP_READ_FIXED when backed by RegisteredBuffer)
/// for `file_slot` at `read_offset`.
void submit_chunk_read(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot,
                       std::uint64_t read_offset, OwnedBuffer buffer) {
  FileSlot& file = state->file_slots[static_cast<std::size_t>(file_slot)];
  file.reads_in_flight += 1U;
  const dojio::FileDescriptor fd = file.fd;
  const std::chrono::steady_clock::time_point submitted = std::chrono::steady_clock::now();

  auto on_read_done = [state, file_slot, read_offset, submitted](dojio::RingEngine& inner, std::uint64_t bytes,
                                                                 OwnedBuffer returned_buffer,
                                                                 std::optional<dojio::ErrorCode> error) {
    const std::uint64_t io_nanoseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - submitted).count());
    DemoStateValue local_inner = state;
    local_inner->metrics->io_operations.fetch_add(1, std::memory_order_relaxed);
    local_inner->metrics->io_nanoseconds.fetch_add(io_nanoseconds, std::memory_order_relaxed);

    FileSlot& current = local_inner->file_slots[static_cast<std::size_t>(file_slot)];
    current.reads_in_flight -= 1U;

    if (error.has_value()) {
      if (returned_buffer.valid()) {
        release_buffer(*local_inner, current, std::move(returned_buffer));
      } else {
        // The buffer owned by the failed Action is released automatically when the
        // Action is destroyed; update the accounting immediately.
        local_inner->active_buffers -= 1U;
        current.buffers_held -= 1U;
        if (current.buffers_held == 0U) {
          local_inner->files_holding_buffers -= 1U;
        }
      }
      if (!current.flags.test(file_flag::k_failed)) {
        fmt::print(stderr, "demo_sha256: {}: {}\n", current.path, dojio::detail::describe(*error));
        local_inner->flags.set(demo_flag::k_had_error);
        current.flags.set(file_flag::k_failed);
      }
      drive_file(inner, local_inner, file_slot);
      return;
    }

    if (current.flags.test(file_flag::k_failed)) {
      release_buffer(*local_inner, current, std::move(returned_buffer));
      drive_file(inner, local_inner, file_slot);
      return;
    }

    local_inner->metrics->bytes_read.fetch_add(bytes, std::memory_order_relaxed);
    if (bytes == 0U) {
      release_buffer(*local_inner, current, std::move(returned_buffer));
      if (read_offset < current.eof_offset) {
        current.eof_offset = read_offset;
      }
      drive_file(inner, local_inner, file_slot);
      return;
    }

    if (bytes == k_chunk_size) {
      current.flags.set(file_flag::k_multi_chunk);
    } else {
      // Short read (typically the final partial chunk of a file): drop any prefetched
      // ready chunks beyond this offset and rewind next_read_offset so an exact EOF
      // check (or continuation on a genuine mid-file short read) is issued at
      // read_offset + bytes.
      const std::uint64_t chunk_end = read_offset + bytes;
      if (chunk_end < current.next_read_offset) {
        current.next_read_offset = chunk_end;
      }
      auto it = current.ready_chunks.begin();
      while (it != current.ready_chunks.end()) {
        if (it->offset > read_offset) {
          release_buffer(*local_inner, current, std::move(it->buffer));
          it = current.ready_chunks.erase(it);
        } else {
          it += 1;
        }
      }
    }

    if (read_offset < current.next_hash_offset || read_offset >= current.eof_offset) {
      release_buffer(*local_inner, current, std::move(returned_buffer));
    } else {
      current.ready_chunks.push_back(ReadyChunk{read_offset, bytes, std::move(returned_buffer)});
    }
    drive_file(inner, local_inner, file_slot);
  };

  if (static_cast<bool>(buffer.fixed)) {
    engine.submit(
        dojio::pread(fd, read_offset, std::move(buffer.fixed)),
        [on_read_done](dojio::RingEngine& inner, dojio::PreadOp<dojio::RegisteredBuffer>::result result) mutable {
          if (!result.has_value()) {
            // The RegisteredBuffer inside the failed Action is returned to the pool
            // automatically when the Action is destroyed; pass an empty OwnedBuffer here
            // and keep buffer accounting consistent by decrementing before release.
            on_read_done(inner, 0U, OwnedBuffer{}, result.error());
            return;
          }
          OwnedBuffer owned{};
          owned.fixed = std::move(result->buffer);
          on_read_done(inner, result->size, std::move(owned), std::nullopt);
        });
  } else {
    std::vector<std::byte> fallback = std::move(buffer.fallback);
    engine.submit(
        dojio::pread(fd, read_offset, std::move(fallback)),
        [on_read_done](dojio::RingEngine& inner, dojio::PreadOp<std::vector<std::byte>>::result result) mutable {
          if (!result.has_value()) {
            on_read_done(inner, 0U, OwnedBuffer{}, result.error());
            return;
          }
          OwnedBuffer owned{};
          owned.fallback = std::move(result->buffer);
          if (owned.fallback.size() != static_cast<std::size_t>(k_chunk_size)) {
            owned.fallback.resize(static_cast<std::size_t>(k_chunk_size));
          }
          on_read_done(inner, result->size, std::move(owned), std::nullopt);
        });
  }
}

/// Drops every buffered ready chunk of `file` and returns its buffers to the pool.
void discard_ready_chunks(DemoState& state, FileSlot& file) {
  for (ReadyChunk& chunk : file.ready_chunks) {
    release_buffer(state, file, std::move(chunk.buffer));
  }
  file.ready_chunks.clear();
}

/// Advances the per-file read-ahead + hash pipeline on the RingEngine thread.
void drive_file(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot) {
  DemoState& demo = *state;
  FileSlot& file = demo.file_slots[static_cast<std::size_t>(file_slot)];

  if (file.flags.test(file_flag::k_failed)) {
    discard_ready_chunks(demo, file);
    if (file.reads_in_flight == 0U && !file.flags.test(file_flag::k_hash_in_flight) &&
        !file.flags.test(file_flag::k_closing)) {
      file.flags.set(file_flag::k_closing);
      close_and_finish(engine, state, file_slot);
    }
    return;
  }

  // 1. Dispatch up to k_max_batch_chunks contiguous in-order chunks to the MultiActor if
  //    no hash is currently in flight for this file.
  if (!file.flags.test(file_flag::k_hash_in_flight)) {
    // Discard any ready chunks that have fallen behind next_hash_offset.
    auto it = file.ready_chunks.begin();
    while (it != file.ready_chunks.end()) {
      if (it->offset < file.next_hash_offset) {
        release_buffer(demo, file, std::move(it->buffer));
        it = file.ready_chunks.erase(it);
      } else {
        it += 1;
      }
    }

    ChunkTask task{};
    task.file_slot = file_slot;
    std::uint64_t expected_offset = file.next_hash_offset;
    while (task.count < k_max_batch_chunks) {
      auto next_it =
          std::find_if(file.ready_chunks.begin(), file.ready_chunks.end(),
                       [expected_offset](const ReadyChunk& chunk) { return chunk.offset == expected_offset; });
      if (next_it == file.ready_chunks.end()) {
        break;
      }
      if (task.count == 0U && next_it->size <= k_inline_hash_threshold) {
        // Tiny chunk: hashing inline takes a few microseconds, less than a cross-thread
        // mailbox + eventfd wakeup round-trip.
        ReadyChunk tiny = std::move(*next_it);
        file.ready_chunks.erase(next_it);
        const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        file.sha.update(std::span<const std::byte>{tiny.buffer.data(), static_cast<std::size_t>(tiny.size)});
        const std::uint64_t hash_nanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        demo.metrics->hash_bytes.fetch_add(tiny.size, std::memory_order_relaxed);
        demo.metrics->hash_operations.fetch_add(1, std::memory_order_relaxed);
        demo.metrics->hash_nanoseconds.fetch_add(hash_nanoseconds, std::memory_order_relaxed);
        file.next_hash_offset += tiny.size;
        expected_offset = file.next_hash_offset;
        release_buffer(demo, file, std::move(tiny.buffer));
        continue;
      }
      ReadyChunk chunk = std::move(*next_it);
      file.ready_chunks.erase(next_it);

      const std::uint32_t buf_slot = demo.free_worker_buf_slots.back();
      demo.free_worker_buf_slots.pop_back();
      const std::byte* data_ptr = chunk.buffer.data();
      demo.worker_buffers[static_cast<std::size_t>(buf_slot)] = std::move(chunk.buffer);
      task.slices[static_cast<std::size_t>(task.count)] = ChunkSlice{buf_slot, data_ptr, chunk.size};
      task.count += 1U;
      expected_offset += chunk.size;
    }

    if (task.count > 0U) {
      task.sha = file.sha;
      file.flags.set(file_flag::k_hash_in_flight);
      static_cast<void>(dojio::offload_on(engine, *demo.actor, std::move(task)));
    }
  }

  // 2. Check for completion: EOF reached and all bytes up to eof_offset hashed.
  if (!file.flags.test(file_flag::k_hash_in_flight) && file.next_hash_offset >= file.eof_offset) {
    discard_ready_chunks(demo, file);
    if (file.reads_in_flight == 0U && !file.flags.test(file_flag::k_closing)) {
      const sha256::Digest digest = file.sha.finalize();
      const sha256::Hex hex = sha256::to_hex(digest);
      fmt::print("{} {}\n", file.path, std::string_view{hex.data(), hex.size()});
      demo.hashed_files += 1;
      file.flags.set(file_flag::k_closing);
      close_and_finish(engine, state, file_slot);
    }
    return;
  }

  // 3. Issue asynchronous read-ahead chunks up to the file's dynamic budget.
  //    Small files stay at depth 1 (just the initial read, plus an overlapped EOF check
  //    while chunk 0 hashes); multi-chunk files scale up to k_max_file_readahead when
  //    pool buffers are available.
  std::uint32_t target_reads = 1U;
  if (file.flags.test(file_flag::k_multi_chunk)) {
    const std::uint32_t active_files = std::max<std::uint32_t>(static_cast<std::uint32_t>(demo.limiter.value()), 1U);
    const std::uint32_t fair_share = demo.pool_capacity / active_files;
    target_reads = std::clamp<std::uint32_t>(fair_share, 2U, k_max_file_readahead);
  }

  while (file.next_read_offset < file.eof_offset) {
    const std::uint32_t buffered_reads = file.reads_in_flight + static_cast<std::uint32_t>(file.ready_chunks.size());
    if (buffered_reads >= target_reads) {
      break;
    }
    std::optional<OwnedBuffer> buffer = try_acquire_buffer(demo, file);
    if (!buffer.has_value()) {
      break;
    }
    const std::uint64_t read_offset = file.next_read_offset;
    file.next_read_offset += k_chunk_size;
    submit_chunk_read(engine, state, file_slot, read_offset, std::move(*buffer));
  }
}

/// Takes an in-flight slot and opens the file. Holding the slot from open to close bounds
/// both the open descriptors and the chunk buffer pool. The traversal only calls this
/// while a slot is free, so the increment runs inline.
void open_file(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot) {
  state->limiter.increment_and_do(engine, [state, file_slot](dojio::RingEngine& ring) {
    DemoStateValue local = state;
    const std::uint32_t in_flight = static_cast<std::uint32_t>(local->limiter.value());
    if (in_flight > local->peak_in_flight) {
      local->peak_in_flight = in_flight;
    }
    const std::string& path = local->file_slots[static_cast<std::size_t>(file_slot)].path;
    ring.submit(dojio::open_at(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW),
                [state, file_slot](dojio::RingEngine& open_ring, dojio::OpenAtOp::result opened_file) {
                  DemoStateValue local_inner = state;
                  FileSlot& file = local_inner->file_slots[static_cast<std::size_t>(file_slot)];
                  if (!opened_file.has_value()) {
                    fmt::print(stderr, "demo_sha256: {}: {}\n", file.path,
                               dojio::detail::describe(opened_file.error()));
                    local_inner->flags.set(demo_flag::k_had_error);
                    close_and_finish(open_ring, local_inner, file_slot);
                    return;
                  }
                  file.fd = opened_file->fd;
                  drive_file(open_ring, local_inner, file_slot);
                });
  });
}

/// Stops the engine once the traversal and every file are finished.
void maybe_finish(dojio::RingEngine& engine, DemoStateValue state) {
  if (state->flags.test(demo_flag::k_traversal_done) && state->pending_files == 0) {
    engine.request_stop();
  }
}

/// Recursive traversal callback. When the in-flight budget is exhausted it moves the
/// walk handle out to pause the traversal; the interrupted entry is re-delivered when the
/// walk is resumed, so it is not lost.
struct TraversalCallback {
  DemoStateValue state;

  dojio::OperationAction operator()(dojio::RingEngine& engine, dojio::Result<dojio::DirRecursiveEntryOpt> result,
                                    dojio::RecursiveDirHandle& handle) const {
    DemoStateValue local = state;
    if (!result.has_value()) {
      fmt::print(stderr, "demo_sha256: {}: traversal: {}\n", local->root, dojio::detail::describe(result.error()));
      local->flags.set(demo_flag::k_had_error);
      return dojio::OperationAction::Continue;
    }
    if (!result->has_value()) {
      local->flags.set(demo_flag::k_traversal_done);
      maybe_finish(engine, local);
      return dojio::OperationAction::Stop;
    }
    const dojio::DirEntry& entry = **result;
    if (entry.type != dojio::DirEntryType::Regular) {
      return dojio::OperationAction::Continue;
    }
    if (local->limiter.value() >= static_cast<std::int64_t>(local->max_in_flight)) {
      // pause the walk on this entry; resuming re-delivers it once a slot is free
      local->paused_walk = std::move(handle);
      return dojio::OperationAction::Continue;
    }
    const std::uint32_t file_slot = local->free_file_slots.back();
    local->free_file_slots.pop_back();
    local->file_slots[static_cast<std::size_t>(file_slot)].reset(join_root_path(local->root, entry.name));
    local->pending_files += 1;
    open_file(engine, local, file_slot);
    return dojio::OperationAction::Continue;
  }
};

/// Resumes a traversal paused by TraversalCallback once the in-flight budget has room.
void resume_traversal_if_paused(dojio::RingEngine& engine, DemoStateValue state) {
  if (!state->paused_walk.valid()) {
    return;
  }
  if (state->limiter.value() >= static_cast<std::int64_t>(state->max_in_flight)) {
    return;
  }
  dojio::RecursiveDirHandle walk = std::move(state->paused_walk);
  state->paused_walk = dojio::RecursiveDirHandle{};
  static_cast<void>(dojio::readdir_recursive(engine, std::move(walk), state->list_options, state->resource,
                                             TraversalCallback{state}));
}

/// Parses a non-negative thread count option.
[[nodiscard]] std::uint32_t parse_jobs(std::uint64_t value, std::uint32_t max_jobs) {
  if (value == 0) {
    return 1;
  }
  const std::uint64_t capped = value > max_jobs ? max_jobs : value;
  return static_cast<std::uint32_t>(capped);
}

} // namespace

int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_sha256",
                           "Asynchronously SHA-256 a directory tree through a dojio RingEngine and a MultiActor pool.");
  // clang-format off
  options.add_options()
      ("j,jobs", "Maximum number of checksum worker threads (default: all cores)", cxxopts::value<std::uint64_t>(), "N")
      ("path", "Root directory to checksum", cxxopts::value<std::string>()->default_value("."), "PATH")
      ("h,help", "Print this help and exit");
  // clang-format on
  options.parse_positional({"path"});
  options.show_positional_help();

  cxxopts::ParseResult args;
  try {
    args = options.parse(argc, argv);
  } catch (const cxxopts::exceptions::exception& error) {
    fmt::print(stderr, "{}: {}\n\n{}", options.program(), error.what(), options.help());
    return 1;
  }
  if (args.count("help") != 0) {
    fmt::print("{}", options.help());
    return 0;
  }

  const std::uint32_t cores = []() {
    const std::uint32_t detected = static_cast<std::uint32_t>(std::thread::hardware_concurrency());
    return detected == 0U ? std::uint32_t{1} : detected;
  }();
  const std::uint32_t jobs = args.count("jobs") != 0 ? parse_jobs(args["jobs"].as<std::uint64_t>(), cores) : cores;
  // Bound open files to 2 * cores and chunk buffers to 2 * max_in_flight (so every file
  // double-buffers I/O against hashing, and lone giant files can read ahead deeper).
  const std::uint32_t max_in_flight = cores * 2U;
  const std::uint32_t pool_capacity = max_in_flight * 2U;

  const std::string root = args["path"].as<std::string>();

  // Scratch allocator for the traversal paths, the limiter waiters and the recursive
  // callback. It must outlive the RingEngine: tearing the engine down can still release
  // a continuation that holds a DemoState (and therefore the limiter), so the pool is
  // declared before the engine (and destroyed after it).
  std::pmr::pool_options pool_options;
  pool_options.largest_required_pool_block = 65536;
  std::pmr::unsynchronized_pool_resource pool(pool_options, std::pmr::get_default_resource());
  std::pmr::memory_resource* resource = &pool;
  std::pmr::string root_path(root.data(), root.size(), resource);

  auto engine = dojio::result_or_fail(dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 1024}),
                                      "demo_sha256: ring engine");

  // Register a fixed-buffer pool on the ring for zero-copy IORING_OP_READ_FIXED reads;
  // fall back to heap buffers if the environment disallows locking the pool memory.
  std::optional<dojio::RegisteredMemoryPool> fixed_pool;
  auto pool_result = dojio::RegisteredMemoryPool::create(engine->ring(), k_chunk_size, pool_capacity);
  if (pool_result.has_value()) {
    fixed_pool.emplace(std::move(pool_result).value());
  }

  MetricsValue metrics = MetricsValue::make();
  DemoStateValue state = DemoStateValue::make(max_in_flight, pool_capacity, std::move(fixed_pool), metrics, resource);

  dojio::MultiActorOptions actor_options;
  actor_options.min_threads = 1U;
  actor_options.nominal_threads = jobs;
  actor_options.max_threads = jobs;
  auto actor = dojio::make_multi_actor<ChunkTask, ChunkDone>(
      dojio::make_multi_mailbox<ChunkTask>(),
      [metrics](ChunkTask task) -> ChunkDone {
        const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        ChunkDone done{};
        done.file_slot = task.file_slot;
        done.count = task.count;
        for (std::uint32_t index = 0; index < task.count; ++index) {
          const ChunkSlice& slice = task.slices[static_cast<std::size_t>(index)];
          task.sha.update(std::span<const std::byte>{slice.data, static_cast<std::size_t>(slice.size)});
          done.buf_slots[static_cast<std::size_t>(index)] = slice.buf_slot;
          done.total_size += slice.size;
        }
        const std::uint64_t hash_nanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        metrics->hash_bytes.fetch_add(done.total_size, std::memory_order_relaxed);
        metrics->hash_operations.fetch_add(task.count, std::memory_order_relaxed);
        metrics->hash_nanoseconds.fetch_add(hash_nanoseconds, std::memory_order_relaxed);
        done.sha = task.sha;
        return done;
      },
      actor_options);

  state->actor = &actor;

  auto registration =
      actor.register_results(*engine, [state](dojio::RingEngine& ring, dojio::Result<ChunkDone> result) {
        if (!result.has_value()) {
          // only the terminal mailbox close result remains unattributable to a file;
          // dropping it is accepted (every file is finished before the stop)
          state->flags.set(demo_flag::k_had_error);
          return;
        }
        DemoStateValue local = state;
        FileSlot& file = local->file_slots[static_cast<std::size_t>(result->file_slot)];
        for (std::uint32_t index = 0; index < result->count; ++index) {
          const std::uint32_t buf_slot = result->buf_slots[static_cast<std::size_t>(index)];
          OwnedBuffer finished_buffer = std::move(local->worker_buffers[static_cast<std::size_t>(buf_slot)]);
          local->free_worker_buf_slots.push_back(buf_slot);
          release_buffer(*local, file, std::move(finished_buffer));
        }

        file.flags.reset(file_flag::k_hash_in_flight);
        file.sha = result->sha;
        file.next_hash_offset += result->total_size;
        drive_file(ring, local, result->file_slot);
      });
  if (!registration.has_value()) {
    fmt::print(stderr, "demo_sha256: cannot register the result mailbox\n");
    return 1;
  }

  dojio::ReaddirRecursiveOptions list_options;
  list_options.readdir.bulk_size = 64;
  state->root = root;
  state->list_options = list_options;
  state->resource = resource;

  const std::chrono::steady_clock::time_point process_started = std::chrono::steady_clock::now();

  engine->submit(dojio::opendir(std::move(root_path)),
                 [state](dojio::RingEngine& ring, dojio::OpenDirOp::result opened) {
                   if (!opened.has_value()) {
                     fmt::print(stderr, "demo_sha256: {}: {}\n", state->root, dojio::detail::describe(opened.error()));
                     state->flags.set(demo_flag::k_had_error);
                     state->flags.set(demo_flag::k_traversal_done);
                     maybe_finish(ring, state);
                     return;
                   }
                   // the reported names are relative to the open point, so the demo
                   // rebuilds its own root prefix for display and for open(2)
                   static_cast<void>(dojio::readdir_recursive(ring, std::move(opened).value(), state->list_options,
                                                              state->resource, TraversalCallback{state}));
                 });

  engine->process(dojio::RingEngine::ProcessMode::Forever);

  const std::chrono::steady_clock::time_point process_stopped = std::chrono::steady_clock::now();
  const double wall_seconds = std::chrono::duration<double>(process_stopped - process_started).count();

  // the output mailbox must be closed only after every result was delivered
  registration->close();

  const Metrics& measured = *metrics;
  const std::uint64_t bytes_read = measured.bytes_read.load(std::memory_order_relaxed);
  const std::uint64_t io_operations = measured.io_operations.load(std::memory_order_relaxed);
  const std::uint64_t io_nanoseconds = measured.io_nanoseconds.load(std::memory_order_relaxed);
  const std::uint64_t hash_bytes = measured.hash_bytes.load(std::memory_order_relaxed);
  const std::uint64_t hash_operations = measured.hash_operations.load(std::memory_order_relaxed);
  const std::uint64_t hash_nanoseconds = measured.hash_nanoseconds.load(std::memory_order_relaxed);

  // make sure every "path checksum" line reaches stdout before the report
  std::fflush(stdout);
  const double average_io_microseconds =
      io_operations == 0 ? 0.0 : (static_cast<double>(io_nanoseconds) / static_cast<double>(io_operations)) / 1.0e3;
  const double average_hash_microseconds =
      hash_operations == 0 ? 0.0
                           : (static_cast<double>(hash_nanoseconds) / static_cast<double>(hash_operations)) / 1.0e3;

  fmt::print(stderr, "demo_sha256 performance report\n");
  fmt::print(stderr, "  files hashed          : {}\n", state->hashed_files);
  fmt::print(stderr, "  I/O read              : {:.2f} MiB in {} pread(2) operations\n", to_mebibytes(bytes_read),
             io_operations);
  fmt::print(stderr, "  I/O time (summed)     : {:.6f} s\n", static_cast<double>(io_nanoseconds) / 1.0e9);
  fmt::print(stderr, "  I/O throughput        : {:.2f} MiB/s\n", mebibytes_per_second(bytes_read, io_nanoseconds));
  fmt::print(stderr, "  average I/O latency   : {:.2f} us\n", average_io_microseconds);
  fmt::print(stderr, "  hash computed         : {:.2f} MiB in {} chunks\n", to_mebibytes(hash_bytes), hash_operations);
  fmt::print(stderr, "  hash time (summed)    : {:.6f} s\n", static_cast<double>(hash_nanoseconds) / 1.0e9);
  fmt::print(stderr, "  hash throughput       : {:.2f} MiB/s\n", mebibytes_per_second(hash_bytes, hash_nanoseconds));
  fmt::print(stderr, "  average hash / chunk  : {:.2f} us\n", average_hash_microseconds);
  fmt::print(stderr, "  wall clock            : {:.6f} s\n", wall_seconds);
  fmt::print(stderr, "  end-to-end throughput : {:.2f} MiB/s\n",
             wall_seconds > 0.0 ? to_mebibytes(bytes_read) / wall_seconds : 0.0);
  fmt::print(stderr, "  peak chunk buffers    : {} / {} ({} MiB cap)\n", state->peak_buffers, pool_capacity,
             (static_cast<std::uint64_t>(pool_capacity) * k_chunk_size) / (1024ULL * 1024ULL));
  fmt::print(stderr, "  worker threads        : {}\n", jobs);
  return state->flags.test(demo_flag::k_had_error) ? 1 : 0;
}
