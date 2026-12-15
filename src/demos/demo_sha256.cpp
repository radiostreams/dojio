// demo_sha256: asynchronous recursive SHA-256 checksum of a directory tree.
//
// The traversal runs on a dojio::RingEngine (opendir + readdir_recursive), every regular
// file is opened and read asynchronously with pread(2), and the bytes are hashed by a
// dojio::MultiActor pool: each 1 MiB chunk is offloaded to the actor, the workers update
// the file's running SHA-256 state, and the engine keeps reading other files meanwhile.
// No file is ever fully loaded: the content is streamed chunk by chunk, so files larger
// than the available memory are supported. The SHA-256 implementation itself is the
// header-only constexpr one in sha256.hpp.
//
// The in-flight budget is a dojio::Limiter (see <dojio/limiter.hpp>): it is a bounded
// counter that parks ring continuations. One slot is taken per file, before its open, and
// released after its close, so at most 2 * hardware_concurrency files are hashed at once.
// A file in flight holds exactly one 1 MiB chunk buffer (recycled through a free list on
// the engine thread), so the same bound caps both the loaded chunk memory and the number
// of open descriptors. When the limiter is exhausted the file's open continuation is
// parked (it does not block the engine) and resumed as another file finishes.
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

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio> // for stderr
#include <memory>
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

/// A reusable 1 MiB chunk buffer.
using ChunkBuffer = std::vector<std::byte>;

/// One chunk handed to the actor: the file identity, its offset, the running hash state
/// and the bytes to hash.
struct ChunkTask {
  std::uint64_t file_id = 0;
  std::uint64_t size = 0;
  sha256::Sha256 sha;
  ChunkBuffer buffer;
};

/// One hashed chunk returned by the actor: the updated state and the buffer to recycle.
struct ChunkDone {
  std::uint64_t file_id = 0;
  std::uint64_t size = 0;
  sha256::Sha256 sha;
  ChunkBuffer buffer;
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

/// Per-file streaming state of the demo (lives on the RingEngine thread).
struct FileState {
  std::string path;
  dojio::FileDescriptor fd;
  sha256::Sha256 sha;
  std::uint64_t offset = 0;
  ChunkBuffer buffer;
};

/// State shared by the traversal and I/O callbacks. It is only accessed from the
/// RingEngine thread, so a SharedValue reference count is sufficient.
struct DemoState {
  DemoState(std::uint32_t max_in_flight, MetricsValue metrics_value, std::pmr::memory_resource* resource)
      : limiter(dojio::create_limiter(0, static_cast<std::int64_t>(max_in_flight), resource)),
        metrics(std::move(metrics_value)) {}

  /// In-flight file counter: parks a file's open continuation when max_in_flight files are
  /// already being hashed and resumes it when another file finishes. A file in flight
  /// holds exactly one chunk buffer, so this bounds both the chunk memory and the number
  /// of open descriptors.
  dojio::Limiter limiter;
  MetricsValue metrics;
  std::vector<std::unique_ptr<FileState>> files;
  /// Idle 1 MiB buffers, recycled when a chunk is hashed or a file ends.
  std::vector<ChunkBuffer> free_buffers;
  /// Files discovered but not fully hashed yet.
  std::uint64_t pending_files = 0;
  /// The recursive traversal reported its end.
  bool traversal_done = false;
  /// At least one file could not be hashed.
  bool had_error = false;
  /// Number of files hashed successfully.
  std::uint64_t hashed_files = 0;
  /// Highest number of files (and therefore chunk buffers) simultaneously in flight.
  std::uint32_t peak_in_flight = 0;
  /// The checksum worker pool.
  dojio::MultiActor<ChunkTask, ChunkDone>* actor = nullptr;
};

using DemoStateValue = dojio::SharedValue<DemoState>;

/// Takes an idle 1 MiB buffer, or allocates one. Only called from the RingEngine thread.
[[nodiscard]] ChunkBuffer acquire_chunk_buffer(DemoState& state) {
  if (state.free_buffers.empty()) {
    return ChunkBuffer(static_cast<std::size_t>(k_chunk_size));
  }
  ChunkBuffer buffer = std::move(state.free_buffers.back());
  state.free_buffers.pop_back();
  return buffer;
}

/// Returns a chunk buffer to the free list. Only called from the RingEngine thread.
void recycle_chunk_buffer(DemoState& state, ChunkBuffer buffer) { state.free_buffers.push_back(std::move(buffer)); }

/// Releases one in-flight file slot and runs the continuation the limiter unblocks. The
/// counter is above min whenever a slot is released, so the decrement runs inline.
void release_in_flight_slot(dojio::RingEngine& engine, DemoStateValue state) {
  state->limiter.decrement_and_do(engine, [](dojio::RingEngine&) {});
}

void open_file(dojio::RingEngine& engine, DemoStateValue state, std::uint64_t file_id);
void start_read(dojio::RingEngine& engine, DemoStateValue state, std::uint64_t file_id);
void maybe_finish(dojio::RingEngine& engine, DemoStateValue state);

/// Closes the file descriptor (asynchronously), releases the in-flight slot and accounts
/// for the finished file.
void close_and_finish(dojio::RingEngine& engine, DemoStateValue state, std::uint64_t file_id) {
  FileState& file = *state->files[file_id];
  if (!file.fd) {
    // the open failed before a descriptor was adopted: no close(2) to wait for
    state->pending_files -= 1;
    release_in_flight_slot(engine, state);
    maybe_finish(engine, state);
    return;
  }
  const dojio::FileDescriptor fd = file.fd;
  file.fd = dojio::FileDescriptor{};
  engine.submit(dojio::close(fd), [state, file_id](dojio::RingEngine& ring, auto /*closed*/) {
    state->pending_files -= 1;
    release_in_flight_slot(ring, state);
    maybe_finish(ring, state);
  });
}

/// Takes an in-flight slot (parking the continuation when the limiter is exhausted) and
/// opens the file. Holding the slot from open to close bounds both the open descriptors
/// and, because a file in flight owns one chunk buffer, the loaded chunk memory.
void open_file(dojio::RingEngine& engine, DemoStateValue state, std::uint64_t file_id) {
  state->limiter.increment_and_do(engine, [state, file_id](dojio::RingEngine& ring) {
    DemoStateValue local = state;
    const std::uint32_t in_flight = static_cast<std::uint32_t>(local->limiter.value());
    if (in_flight > local->peak_in_flight) {
      local->peak_in_flight = in_flight;
    }
    ring.submit(dojio::open_at(local->files[file_id]->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW),
                [state, file_id](dojio::RingEngine& open_ring, dojio::OpenAtOp::result opened_file) {
                  DemoStateValue local_inner = state;
                  if (!opened_file.has_value()) {
                    fmt::print(stderr, "demo_sha256: {}: {}\n", local_inner->files[file_id]->path,
                               dojio::detail::describe(opened_file.error()));
                    local_inner->had_error = true;
                    close_and_finish(open_ring, local_inner, file_id);
                    return;
                  }
                  local_inner->files[file_id]->fd = opened_file->fd;
                  start_read(open_ring, local_inner, file_id);
                });
  });
}

/// Issues the next chunk read of a file (which already holds an in-flight slot).
void start_read(dojio::RingEngine& engine, DemoStateValue state, std::uint64_t file_id) {
  FileState& file = *state->files[file_id];
  file.buffer = acquire_chunk_buffer(*state);
  const std::chrono::steady_clock::time_point submitted = std::chrono::steady_clock::now();
  engine.submit(
      dojio::pread(file.fd, file.offset, std::span<std::byte>{file.buffer}),
      [state, file_id, submitted](dojio::RingEngine& inner, auto result) {
        const std::uint64_t io_nanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - submitted).count());
        DemoStateValue local_inner = state;
        local_inner->metrics->io_operations.fetch_add(1, std::memory_order_relaxed);
        local_inner->metrics->io_nanoseconds.fetch_add(io_nanoseconds, std::memory_order_relaxed);
        FileState& current = *local_inner->files[file_id];
        if (!result.has_value()) {
          fmt::print(stderr, "demo_sha256: {}: {}\n", current.path, dojio::detail::describe(result.error()));
          local_inner->had_error = true;
          recycle_chunk_buffer(*local_inner, std::move(current.buffer));
          close_and_finish(inner, local_inner, file_id);
          return;
        }
        const auto& read = result.value();
        local_inner->metrics->bytes_read.fetch_add(read.size, std::memory_order_relaxed);
        if (read.size == 0) {
          const sha256::Digest digest = current.sha.finalize();
          const sha256::Hex hex = sha256::to_hex(digest);
          fmt::print("{} {}\n", current.path, std::string_view{hex.data(), hex.size()});
          local_inner->hashed_files += 1;
          recycle_chunk_buffer(*local_inner, std::move(current.buffer));
          close_and_finish(inner, local_inner, file_id);
          return;
        }
        ChunkTask task{.file_id = file_id, .size = read.size, .sha = current.sha, .buffer = std::move(current.buffer)};
        static_cast<void>(dojio::offload_on(inner, *local_inner->actor, std::move(task)));
      });
}

/// Stops the engine once the traversal and every file are finished.
void maybe_finish(dojio::RingEngine& engine, DemoStateValue state) {
  if (state->traversal_done && state->pending_files == 0) {
    engine.request_stop();
  }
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
  // the limiter guarantees that at most 2 * cores files are hashed at once, each holding
  // one chunk buffer, so both the loaded chunk memory and the open descriptors are bounded
  const std::uint32_t max_in_flight = cores * 2U;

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

  MetricsValue metrics = MetricsValue::make();

  dojio::MultiActorOptions actor_options;
  actor_options.min_threads = jobs;
  actor_options.nominal_threads = jobs;
  actor_options.max_threads = jobs;
  auto actor = dojio::make_multi_actor<ChunkTask, ChunkDone>(
      dojio::make_multi_mailbox<ChunkTask>(),
      [metrics](ChunkTask task) -> ChunkDone {
        const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        task.sha.update(std::span<const std::byte>{task.buffer.data(), static_cast<std::size_t>(task.size)});
        const std::uint64_t hash_nanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        metrics->hash_bytes.fetch_add(task.size, std::memory_order_relaxed);
        metrics->hash_operations.fetch_add(1, std::memory_order_relaxed);
        metrics->hash_nanoseconds.fetch_add(hash_nanoseconds, std::memory_order_relaxed);
        return ChunkDone{.file_id = task.file_id, .size = task.size, .sha = task.sha, .buffer = std::move(task.buffer)};
      },
      actor_options);

  DemoStateValue state = DemoStateValue::make(max_in_flight, metrics, resource);
  state->actor = &actor;

  auto registration =
      actor.register_results(*engine, [state](dojio::RingEngine& ring, dojio::Result<ChunkDone> result) {
        if (!result.has_value()) {
          // only the terminal mailbox close result remains unattributable to a file;
          // dropping it is accepted (every file is finished before the stop)
          state->had_error = true;
          return;
        }
        DemoStateValue local = state;
        FileState& file = *local->files[result->file_id];
        file.sha = result->sha;
        file.offset += result->size;
        recycle_chunk_buffer(*local, std::move(result->buffer));
        start_read(ring, local, result->file_id);
      });
  if (!registration.has_value()) {
    fmt::print(stderr, "demo_sha256: cannot register the result mailbox\n");
    return 1;
  }

  dojio::ReaddirRecursiveOptions list_options;
  list_options.readdir.bulk_size = 64;

  const std::chrono::steady_clock::time_point process_started = std::chrono::steady_clock::now();

  engine->submit(dojio::opendir(std::move(root_path)), [state, root, list_options, resource](
                                                           dojio::RingEngine& ring, dojio::OpenDirOp::result opened) {
    if (!opened.has_value()) {
      fmt::print(stderr, "demo_sha256: {}: {}\n", root, dojio::detail::describe(opened.error()));
      state->had_error = true;
      state->traversal_done = true;
      maybe_finish(ring, state);
      return;
    }
    // the reported names are relative to the open point, so the demo
    // rebuilds its own root prefix for display and for open(2)
    dojio::readdir_recursive(ring, std::move(opened).value(), list_options, resource,
                             [state, root](dojio::RingEngine& inner, dojio::Result<dojio::DirRecursiveEntryOpt> result,
                                           dojio::RecursiveDirHandle&) -> dojio::OperationAction {
                               if (!result.has_value()) {
                                 fmt::print(stderr, "demo_sha256: {}: traversal: {}\n", root,
                                            dojio::detail::describe(result.error()));
                                 state->had_error = true;
                                 return dojio::OperationAction::Continue;
                               }
                               if (!result->has_value()) {
                                 state->traversal_done = true;
                                 maybe_finish(inner, state);
                                 return dojio::OperationAction::Stop;
                               }
                               const dojio::DirEntry& entry = **result;
                               if (entry.type != dojio::DirEntryType::Regular) {
                                 return dojio::OperationAction::Continue;
                               }
                               std::string path = root;
                               path.push_back('/');
                               path.append(entry.name.data(), entry.name.size());
                               const std::uint64_t file_id = static_cast<std::uint64_t>(state->files.size());
                               auto file = std::make_unique<FileState>();
                               file->path = path;
                               state->files.push_back(std::move(file));
                               state->pending_files += 1;
                               open_file(inner, state, file_id);
                               return dojio::OperationAction::Continue;
                             });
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
  fmt::print(stderr, "  peak chunk buffers    : {} / {} ({} MiB cap)\n", state->peak_in_flight, max_in_flight,
             (static_cast<std::uint64_t>(max_in_flight) * k_chunk_size) / (1024ULL * 1024ULL));
  fmt::print(stderr, "  worker threads        : {}\n", jobs);
  return state->had_error ? 1 : 0;
}
