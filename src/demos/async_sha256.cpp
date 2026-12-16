// demo_async_sha256: asynchronous recursive SHA-256 checksum of a directory tree.
//
// Demonstrates: the full callback-style pipeline on one RingEngine — readdir_recursive
// traversal, fixed-buffer reads via RegisteredMemoryPool::borrow_with_continuation,
// hashing offloaded to a MultiActor worker pool, and a Limiter bounding in-flight files —
// with files streamed chunk by chunk so arbitrarily large files are supported.
//
// The traversal runs on a dojio::RingEngine (opendir + readdir_recursive), every regular
// file is opened and read asynchronously with io_uring fixed-buffer reads
// (IORING_OP_READ_FIXED via dojio::RegisteredMemoryPool::borrow_with_continuation), and
// the bytes are hashed by a dojio::MultiActor pool. Each 1 MiB chunk is moved directly
// into the actor task and destroyed on the worker thread as soon as hashing finishes,
// returning the RegisteredBuffer atomically to the pool and waking any parked
// borrow_with_continuation() waiter on the RingEngine via eventfd. No file is ever fully
// loaded: the content is streamed chunk by chunk, so files larger than the available
// memory are supported. The SHA-256 implementation itself is the header-only constexpr
// one in sha256.hpp (with runtime hardware SHA-2 acceleration where supported).
//
// Every offload_on() call carries the sender of one shared reply MailBox<Result<ChunkDone>>
// owned by the demo. Its receiver is registered once on the RingEngine with
// MailBoxReceiver::register_with_engine(), so completed batches resume the per-file
// pipeline on the RingEngine thread through a callback; the MultiActor itself is never
// registered on the ring and has no shared output mailbox.
//
// The in-flight file budget is a dojio::Limiter (see <dojio/limiter.hpp>): one slot is
// taken per file before its open and released after its close, bounding open files to
// 2 * jobs. The registered buffer pool is sized to max(2 * max_in_flight, 2 *
// k_max_file_readahead) 1 MiB chunks: every active file double-buffers I/O against
// hashing under full concurrency, and lone large files saturate read-ahead up to
// k_max_file_readahead chunks. When all buffers are busy, borrow_with_continuation()
// parks in the RingEngine loop until a worker releases a buffer.
//
// Symlinks encountered during the walk are not hashed: the traversal only reports regular
// entries and every file open uses O_NOFOLLOW, so a symlink entry is skipped and a
// last-component symlink substituted by a race fails with ELOOP.
//
// Output: one "path checksum" line per successfully hashed file on stdout. Errors and
// the final performance report go to stderr, so stdout stays machine-readable.
//
// usage: demo_async_sha256 [OPTIONS] [PATH]
//   -j, --jobs N       maximum number of checksum worker threads (default: all cores)
//   -p, --pool-size N  registered chunk pool capacity in MiB (default: scaled to jobs)
//   -h, --help         print this help and exit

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

/// Maximum number of concurrent read-ahead chunks per large file. Keeps NVMe / page-cache
/// queue depth saturated even during a single-file tail.
inline constexpr std::uint32_t k_max_file_readahead = 8U;

/// Maximum number of contiguous ready chunks batched into a single MultiActor task.
/// Amortizes mailbox and wakeup overhead across multi-megabyte stretches of large files.
inline constexpr std::uint32_t k_max_batch_chunks = 4U;

/// Chunks at or below this size (16 KiB, ~6 us with hardware SHA-2) are hashed inline on
/// the engine thread when ready in order, avoiding a cross-thread mailbox and eventfd
/// round-trip on directories full of tiny files. Larger chunks offload to MultiActor.
inline constexpr std::uint64_t k_inline_hash_threshold = 16ULL * 1024ULL;

/// One batch of contiguous chunks handed to the actor: the file slot, up to
/// k_max_batch_chunks owned RegisteredBuffers (destroyed directly by the worker thread
/// once hashed), and the running SHA-256 state.
struct ChunkTask {
  std::uint32_t file_slot = 0;
  std::uint32_t count = 0;
  std::array<dojio::RegisteredBuffer, k_max_batch_chunks> buffers{};
  sha256::Sha256 sha;
};

/// One hashed batch returned by the actor: the updated SHA-256 state and byte count.
struct ChunkDone {
  std::uint32_t file_slot = 0;
  std::uint64_t total_size = 0;
  sha256::Sha256 sha;
};

/// Result envelope delivered by the MultiActor to the shared reply mailbox.
using ChunkResult = dojio::Result<ChunkDone>;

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
/// The byte count is recorded directly in buffer.size().
struct ReadyChunk {
  std::uint64_t offset = 0;
  dojio::RegisteredBuffer buffer;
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
    borrows_in_flight = 0;
    reads_in_flight = 0;
    ready_chunks.clear();
    flags.reset();
  }

  std::string path;
  dojio::FileDescriptor fd;
  sha256::Sha256 sha;
  std::uint64_t next_read_offset = 0;
  std::uint64_t next_hash_offset = 0;
  std::uint64_t eof_offset = std::numeric_limits<std::uint64_t>::max();
  std::uint32_t borrows_in_flight = 0;
  std::uint32_t reads_in_flight = 0;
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
  DemoState(std::uint32_t max_in_flight_value, dojio::RegisteredMemoryPool fixed_pool_value, MetricsValue metrics_value,
            dojio::MailBoxSender<ChunkResult> result_sender_value, std::pmr::memory_resource* resource_value)
      : registered_pool(std::move(fixed_pool_value)),
        limiter(dojio::create_limiter(0, static_cast<std::int64_t>(max_in_flight_value), resource_value)),
        metrics(std::move(metrics_value)), result_sender(std::move(result_sender_value)),
        max_in_flight(max_in_flight_value), resource(resource_value) {
    file_slots.resize(static_cast<std::size_t>(max_in_flight_value));
    free_file_slots.reserve(static_cast<std::size_t>(max_in_flight_value));
    for (std::uint32_t index = max_in_flight_value; index > 0; --index) {
      free_file_slots.push_back(index - 1U);
    }
  }

  /// Declared BEFORE file_slots so every buffered chunk is returned before the pool is
  /// destroyed.
  dojio::RegisteredMemoryPool registered_pool;
  /// In-flight file counter: bounds the number of simultaneously open files.
  dojio::Limiter limiter;
  MetricsValue metrics;
  /// Reply mailbox sender passed with every offloaded hash task; the matching receiver
  /// is registered on the RingEngine and resumes the per-file pipeline in drive_file().
  dojio::MailBoxSender<ChunkResult> result_sender;
  /// Fixed pool of recycled FileSlots (bounded to max_in_flight).
  std::vector<FileSlot> file_slots;
  std::vector<std::uint32_t> free_file_slots;
  /// Peak number of registered chunk buffers simultaneously borrowed.
  std::uint32_t peak_buffers = 0;
  /// Files discovered but not fully hashed yet.
  std::uint64_t pending_files = 0;
  /// Number of files hashed successfully.
  std::uint64_t hashed_files = 0;
  /// Maximum number of files in flight.
  std::uint32_t max_in_flight = 0;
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

/// Releases one in-flight file slot and resumes a paused traversal when a slot is free.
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

/// Submits one asynchronous fixed-buffer pread (IORING_OP_READ_FIXED) for `file_slot`.
void submit_chunk_read(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot,
                       std::uint64_t read_offset, dojio::RegisteredBuffer buffer) {
  FileSlot& file = state->file_slots[static_cast<std::size_t>(file_slot)];
  file.reads_in_flight += 1U;
  const dojio::FileDescriptor fd = file.fd;
  const std::chrono::steady_clock::time_point submitted = std::chrono::steady_clock::now();

  engine.submit(
      dojio::pread(fd, read_offset, std::move(buffer)),
      [state, file_slot, read_offset, submitted](dojio::RingEngine& inner,
                                                 dojio::PreadOp<dojio::RegisteredBuffer>::result result) {
        const std::uint64_t io_nanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - submitted).count());
        DemoStateValue local = state;
        local->metrics->io_operations.fetch_add(1, std::memory_order_relaxed);
        local->metrics->io_nanoseconds.fetch_add(io_nanoseconds, std::memory_order_relaxed);

        FileSlot& current = local->file_slots[static_cast<std::size_t>(file_slot)];
        current.reads_in_flight -= 1U;

        if (!result.has_value()) {
          if (!current.flags.test(file_flag::k_failed)) {
            fmt::print(stderr, "demo_async_sha256: {}: {}\n", current.path, dojio::detail::describe(result.error()));
            local->flags.set(demo_flag::k_had_error);
            current.flags.set(file_flag::k_failed);
          }
          drive_file(inner, local, file_slot);
          return;
        }

        if (current.flags.test(file_flag::k_failed)) {
          drive_file(inner, local, file_slot);
          return;
        }

        const std::uint64_t bytes = result->size;
        local->metrics->bytes_read.fetch_add(bytes, std::memory_order_relaxed);
        if (bytes == 0U) {
          if (read_offset < current.eof_offset) {
            current.eof_offset = read_offset;
          }
          drive_file(inner, local, file_slot);
          return;
        }

        if (bytes == k_chunk_size) {
          current.flags.set(file_flag::k_multi_chunk);
        } else {
          // Short read (typically the final partial chunk): drop prefetched chunks
          // beyond this offset and rewind next_read_offset for the EOF check.
          const std::uint64_t chunk_end = read_offset + bytes;
          if (chunk_end < current.next_read_offset) {
            current.next_read_offset = chunk_end;
          }
          std::erase_if(current.ready_chunks,
                        [read_offset](const ReadyChunk& chunk) { return chunk.offset > read_offset; });
        }

        if (read_offset >= current.next_hash_offset && read_offset < current.eof_offset) {
          current.ready_chunks.push_back(ReadyChunk{read_offset, std::move(result->buffer)});
        }
        drive_file(inner, local, file_slot);
      });
}

/// Borrows a registered buffer in continuation-passing style and submits the next chunk
/// read for `file_slot`. If the pool is empty, this parks in the RingEngine loop until a
/// worker thread returns a buffer.
void request_chunk_read(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot) {
  FileSlot& file = state->file_slots[static_cast<std::size_t>(file_slot)];
  file.borrows_in_flight += 1U;
  state->registered_pool.borrow_with_continuation(
      engine, [state, file_slot](dojio::RingEngine& ring, dojio::Result<dojio::RegisteredBuffer> borrowed) {
        DemoStateValue local = state;
        FileSlot& current = local->file_slots[static_cast<std::size_t>(file_slot)];
        current.borrows_in_flight -= 1U;

        if (!borrowed.has_value()) {
          if (!current.flags.test(file_flag::k_failed)) {
            fmt::print(stderr, "demo_async_sha256: {}: {}\n", current.path, dojio::detail::describe(borrowed.error()));
            local->flags.set(demo_flag::k_had_error);
            current.flags.set(file_flag::k_failed);
          }
          drive_file(ring, local, file_slot);
          return;
        }

        if (current.flags.test(file_flag::k_failed) || current.next_read_offset >= current.eof_offset) {
          // Buffer drops at scope exit, returning it to the pool and waking the next waiter.
          drive_file(ring, local, file_slot);
          return;
        }

        const std::uint32_t active = static_cast<std::uint32_t>(local->registered_pool.active_count());
        if (active > local->peak_buffers) {
          local->peak_buffers = active;
        }
        const std::uint64_t read_offset = current.next_read_offset;
        current.next_read_offset += k_chunk_size;
        submit_chunk_read(ring, local, file_slot, read_offset, std::move(borrowed).value());
      });
}

/// Advances the per-file read-ahead + hash pipeline on the RingEngine thread.
void drive_file(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot) {
  DemoState& demo = *state;
  FileSlot& file = demo.file_slots[static_cast<std::size_t>(file_slot)];

  if (file.flags.test(file_flag::k_failed)) {
    file.ready_chunks.clear();
    if (file.reads_in_flight == 0U && file.borrows_in_flight == 0U && !file.flags.test(file_flag::k_hash_in_flight) &&
        !file.flags.test(file_flag::k_closing)) {
      file.flags.set(file_flag::k_closing);
      close_and_finish(engine, state, file_slot);
    }
    return;
  }

  // 1. Dispatch up to k_max_batch_chunks contiguous in-order chunks to the MultiActor if
  //    no hash is currently in flight for this file.
  if (!file.flags.test(file_flag::k_hash_in_flight)) {
    std::erase_if(file.ready_chunks,
                  [offset = file.next_hash_offset](const ReadyChunk& chunk) { return chunk.offset < offset; });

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
      if (task.count == 0U && next_it->buffer.size() <= k_inline_hash_threshold) {
        // Tiny chunk: hash inline on the engine thread to avoid a cross-thread round-trip.
        ReadyChunk tiny = std::move(*next_it);
        file.ready_chunks.erase(next_it);
        const std::uint64_t chunk_bytes = tiny.buffer.size();
        const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        file.sha.update(std::span<const std::byte>{tiny.buffer.data(), static_cast<std::size_t>(chunk_bytes)});
        const std::uint64_t hash_nanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        demo.metrics->hash_bytes.fetch_add(chunk_bytes, std::memory_order_relaxed);
        demo.metrics->hash_operations.fetch_add(1, std::memory_order_relaxed);
        demo.metrics->hash_nanoseconds.fetch_add(hash_nanoseconds, std::memory_order_relaxed);
        file.next_hash_offset += chunk_bytes;
        expected_offset = file.next_hash_offset;
        continue;
      }
      ReadyChunk chunk = std::move(*next_it);
      file.ready_chunks.erase(next_it);
      expected_offset += chunk.buffer.size();
      task.buffers[static_cast<std::size_t>(task.count)] = std::move(chunk.buffer);
      task.count += 1U;
    }

    if (task.count > 0U) {
      task.sha = file.sha;
      file.flags.set(file_flag::k_hash_in_flight);
      static_cast<void>(dojio::offload_on(engine, *demo.actor, std::move(task), demo.result_sender));
    }
  }

  // 2. Check for completion: EOF reached and all bytes up to eof_offset hashed.
  if (!file.flags.test(file_flag::k_hash_in_flight) && file.next_hash_offset >= file.eof_offset) {
    file.ready_chunks.clear();
    if (file.reads_in_flight == 0U && file.borrows_in_flight == 0U && !file.flags.test(file_flag::k_closing)) {
      const sha256::Digest digest = file.sha.finalize();
      const sha256::Hex hex = sha256::to_hex(digest);
      fmt::print("{} {}\n", file.path, std::string_view{hex.data(), hex.size()});
      demo.hashed_files += 1;
      file.flags.set(file_flag::k_closing);
      close_and_finish(engine, state, file_slot);
    }
    return;
  }

  // 3. Issue asynchronous read-ahead chunks up to the file's dynamic budget via
  //    borrow_with_continuation().
  std::uint32_t target_reads = 1U;
  if (file.flags.test(file_flag::k_multi_chunk)) {
    const std::uint32_t active_files = std::max<std::uint32_t>(static_cast<std::uint32_t>(demo.limiter.value()), 1U);
    const std::uint32_t fair_share = static_cast<std::uint32_t>(demo.registered_pool.capacity()) / active_files;
    target_reads = std::clamp<std::uint32_t>(fair_share, 2U, k_max_file_readahead);
  }

  while (file.next_read_offset < file.eof_offset) {
    const std::uint32_t buffered_reads =
        file.borrows_in_flight + file.reads_in_flight + static_cast<std::uint32_t>(file.ready_chunks.size());
    if (buffered_reads >= target_reads) {
      break;
    }
    request_chunk_read(engine, state, file_slot);
  }
}

/// Takes an in-flight slot and opens the file.
void open_file(dojio::RingEngine& engine, DemoStateValue state, std::uint32_t file_slot) {
  state->limiter.increment_and_do(engine, [state, file_slot](dojio::RingEngine& ring) {
    const std::string& path = state->file_slots[static_cast<std::size_t>(file_slot)].path;
    ring.submit(dojio::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW),
                [state, file_slot](dojio::RingEngine& open_ring, dojio::OpenAtOp::result opened_file) {
                  DemoStateValue local = state;
                  FileSlot& file = local->file_slots[static_cast<std::size_t>(file_slot)];
                  if (!opened_file.has_value()) {
                    fmt::print(stderr, "demo_async_sha256: {}: {}\n", file.path,
                               dojio::detail::describe(opened_file.error()));
                    local->flags.set(demo_flag::k_had_error);
                    close_and_finish(open_ring, local, file_slot);
                    return;
                  }
                  file.fd = opened_file->fd;
                  drive_file(open_ring, local, file_slot);
                });
  });
}

/// Stops the engine once the traversal and every file are finished.
void maybe_finish(dojio::RingEngine& engine, DemoStateValue state) {
  if (state->flags.test(demo_flag::k_traversal_done) && state->pending_files == 0) {
    engine.request_stop();
  }
}

/// Recursive traversal callback. Pauses the walk when the in-flight file budget is full.
struct TraversalCallback {
  DemoStateValue state;

  dojio::OperationAction operator()(dojio::RingEngine& engine, dojio::Result<dojio::DirRecursiveEntryOpt> result,
                                    dojio::RecursiveDirHandle& handle) const {
    DemoStateValue local = state;
    if (!result.has_value()) {
      fmt::print(stderr, "demo_async_sha256: {}: traversal: {}\n", local->root,
                 dojio::detail::describe(result.error()));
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

/// Parses a registered pool capacity (chunk count). Clamped to a minimum of two chunks
/// (the double buffering the pipeline relies on) and to the io_uring fixed-buffer index
/// range, so that an explicit --pool-size can never trip a precondition.
[[nodiscard]] std::uint32_t parse_pool_size(std::uint64_t value) {
  constexpr std::uint64_t k_min_pool_chunks = 2;
  constexpr std::uint64_t k_max_pool_chunks = std::numeric_limits<std::uint16_t>::max();
  if (value < k_min_pool_chunks) {
    return static_cast<std::uint32_t>(k_min_pool_chunks);
  }
  return static_cast<std::uint32_t>(value > k_max_pool_chunks ? k_max_pool_chunks : value);
}

} // namespace

/// Command-line entry point: parses options, creates the ring engine, registered pool,
/// MultiActor and reply mailbox, runs the event loop until every file finished, then
/// prints the metrics report. Returns 0 on success and 1 on argument/setup errors; file
/// errors are reported on stderr and reflected in the exit status.
int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_async_sha256",
                           "Asynchronously SHA-256 a directory tree through a dojio RingEngine and a MultiActor pool.");
  // clang-format off
  options.add_options()
      ("j,jobs", "Maximum number of checksum worker threads (default: all cores)", cxxopts::value<std::uint64_t>(), "N")
      ("p,pool-size", "Registered chunk pool capacity in MiB (default: scaled to jobs)",
       cxxopts::value<std::uint64_t>(), "N")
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
  // Scale open-file concurrency with worker count, and size the registered chunk pool so
  // every active file can double-buffer I/O against hashing while lone large files
  // saturate read-ahead up to k_max_file_readahead. An explicit --pool-size overrides the
  // job-scaled default, which lets constrained environments (CI, low memlock) bound the
  // pool independently of the worker count.
  const std::uint32_t max_in_flight = jobs * 2U;
  const std::uint32_t pool_capacity = args.count("pool-size") != 0
                                          ? parse_pool_size(args["pool-size"].as<std::uint64_t>())
                                          : std::max<std::uint32_t>(max_in_flight * 2U, k_max_file_readahead * 2U);

  const std::string root = args["path"].as<std::string>();

  // Scratch allocator for traversal paths and limiter waiters; declared first so it
  // outlives the RingEngine and DemoState.
  std::pmr::pool_options pool_options;
  pool_options.largest_required_pool_block = 65536;
  std::pmr::unsynchronized_pool_resource scratch_pool(pool_options, std::pmr::get_default_resource());
  std::pmr::memory_resource* resource = &scratch_pool;
  std::pmr::string root_path(root.data(), root.size(), resource);

  auto engine = dojio::result_or_fail(dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 1024}),
                                      "demo_async_sha256: ring engine");

  dojio::RegisteredMemoryPool fixed_pool =
      dojio::result_or_fail(dojio::RegisteredMemoryPool::create(engine->ring(), k_chunk_size, pool_capacity),
                            "demo_async_sha256: registered memory pool");

  MetricsValue metrics = MetricsValue::make();
  // Shared reply mailbox: MultiActor workers publish each batch's Result<ChunkDone> here
  // and the engine-side callback below advances the corresponding file_slot.
  auto result_mailbox = dojio::make_mailbox<ChunkResult>();
  auto result_receiver = result_mailbox.receiver_mailbox();
  if (!result_receiver.has_value()) {
    fmt::print(stderr, "demo_async_sha256: cannot claim the result mailbox\n");
    return 1;
  }
  dojio::MailBoxSender<ChunkResult> result_sender = result_mailbox.sender_mailbox();
  DemoStateValue state =
      DemoStateValue::make(max_in_flight, std::move(fixed_pool), metrics, std::move(result_sender), resource);

  double wall_seconds = 0.0;
  {
    dojio::MultiActorOptions actor_options;
    actor_options.min_threads = 1U;
    actor_options.nominal_threads = jobs;
    actor_options.max_threads = jobs;
    auto actor = dojio::make_multi_actor<ChunkTask, ChunkDone>(
        [metrics](ChunkTask task) -> ChunkDone {
          const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
          ChunkDone done{};
          done.file_slot = task.file_slot;
          for (std::uint32_t index = 0; index < task.count; ++index) {
            dojio::RegisteredBuffer buf = std::move(task.buffers[static_cast<std::size_t>(index)]);
            const std::uint64_t chunk_bytes = buf.size();
            task.sha.update(std::span<const std::byte>{buf.data(), static_cast<std::size_t>(chunk_bytes)});
            done.total_size += chunk_bytes;
            // buf is destroyed here on the worker thread, returning its chunk to the pool
            // immediately and waking any parked borrow_with_continuation() waiter.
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

    // The reply mailbox item is already Result<ChunkDone>, so the engine registration
    // wraps it once more: the outer Result is the mailbox close/cancel envelope and the
    // inner Result is the processor's output. Unwrap both on the RingEngine thread before
    // resuming the file pipeline.
    auto registration = result_receiver->register_with_engine(
        *engine, [state](dojio::RingEngine& ring, dojio::Result<ChunkResult> envelope) {
          if (!envelope.has_value() || !envelope->has_value()) {
            state->flags.set(demo_flag::k_had_error);
            return;
          }
          const ChunkDone& result = envelope->value();
          DemoStateValue local = state;
          FileSlot& file = local->file_slots[static_cast<std::size_t>(result.file_slot)];
          file.flags.reset(file_flag::k_hash_in_flight);
          file.sha = result.sha;
          file.next_hash_offset += result.total_size;
          drive_file(ring, local, result.file_slot);
        });
    if (!registration.has_value()) {
      fmt::print(stderr, "demo_async_sha256: cannot register the result mailbox\n");
      return 1;
    }

    dojio::ReaddirRecursiveOptions list_options;
    list_options.readdir.bulk_size = 64;
    state->root = root;
    state->list_options = list_options;
    state->resource = resource;

    const std::chrono::steady_clock::time_point process_started = std::chrono::steady_clock::now();

    engine->submit(
        dojio::opendir(std::move(root_path)), [state](dojio::RingEngine& ring, dojio::OpenDirOp::result opened) {
          if (!opened.has_value()) {
            fmt::print(stderr, "demo_async_sha256: {}: {}\n", state->root, dojio::detail::describe(opened.error()));
            state->flags.set(demo_flag::k_had_error);
            state->flags.set(demo_flag::k_traversal_done);
            maybe_finish(ring, state);
            return;
          }
          static_cast<void>(dojio::readdir_recursive(ring, std::move(opened).value(), state->list_options,
                                                     state->resource, TraversalCallback{state}));
        });

    engine->process(dojio::RingEngine::ProcessMode::Forever);

    const std::chrono::steady_clock::time_point process_stopped = std::chrono::steady_clock::now();
    wall_seconds = std::chrono::duration<double>(process_stopped - process_started).count();

    state->result_sender.close();
    state->actor = nullptr;
  }
  // Destroy the RingEngine before state (and its RegisteredMemoryPool) so every pending
  // ring action and WaiterGuard is torn down before the pool checks its invariants.
  engine.reset();

  const Metrics& measured = *metrics;
  const std::uint64_t bytes_read = measured.bytes_read.load(std::memory_order_relaxed);
  const std::uint64_t io_operations = measured.io_operations.load(std::memory_order_relaxed);
  const std::uint64_t io_nanoseconds = measured.io_nanoseconds.load(std::memory_order_relaxed);
  const std::uint64_t hash_bytes = measured.hash_bytes.load(std::memory_order_relaxed);
  const std::uint64_t hash_operations = measured.hash_operations.load(std::memory_order_relaxed);
  const std::uint64_t hash_nanoseconds = measured.hash_nanoseconds.load(std::memory_order_relaxed);

  std::fflush(stdout);
  const double average_io_microseconds =
      io_operations == 0 ? 0.0 : (static_cast<double>(io_nanoseconds) / static_cast<double>(io_operations)) / 1.0e3;
  const double average_hash_microseconds =
      hash_operations == 0 ? 0.0
                           : (static_cast<double>(hash_nanoseconds) / static_cast<double>(hash_operations)) / 1.0e3;

  fmt::print(stderr, "demo_async_sha256 performance report\n");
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
