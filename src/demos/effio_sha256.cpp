// demo_effio_sha256: recursive streaming SHA-256 of a directory tree, effio edition.
//
// Demonstrates: one fiber per file on a FiberScheduler, with fixed-buffer preads from
// a RegisteredMemoryPool, large chunks offloaded to a MultiActor worker pool while the
// next pread is already in flight, and semaphores bounding open files / buffers —
// all in direct style, without callback state machines.
//
// Each regular file is hashed by its own fiber: the fiber opens the file, issues
// fixed-buffer preads from a dojio::RegisteredMemoryPool and offloads chunks larger
// than 16 KiB to a dojio::MultiActor worker pool while the next pread is already in
// flight. Small chunks are hashed inline on the scheduler thread. The traversal uses
// opendir_generator recursively, and a pair of semaphores bounds the open files and
// registered buffers without callback state machines.
//
// usage: demo_effio_sha256 [OPTIONS] [PATH]
//   -j, --jobs N       maximum number of checksum worker threads (default: all cores)
//   -p, --pool-size N  registered chunk pool capacity in MiB (default: scaled to jobs)
//   -h, --help         print this help and exit

#include "sha256.hpp"

#include <fcntl.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio> // for stderr
#include <cxxopts.hpp>
#include <fmt/format.h>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <dojio/dojio.hpp>

namespace {

/// Size of one streamed chunk: 1 MiB.
inline constexpr std::uint64_t k_chunk_size = 1024ULL * 1024ULL;
/// Chunks at or below 16 KiB are hashed inline instead of crossing the worker mailbox.
inline constexpr std::uint64_t k_inline_hash_threshold = 16ULL * 1024ULL;
/// Minimum registered pool capacity: double buffering needs two chunks per file.
inline constexpr std::uint64_t k_min_pool_chunks = 2;

/// Result of one offloaded chunk: the updated SHA-256 state.
struct ChunkDone;

/// One offloaded chunk: the file hash state, its fixed buffer and the fiber waiter.
struct ChunkTask {
  dojio::RegisteredBuffer buffer{};
  sha256::Sha256 sha{};
  std::shared_ptr<dojio::effio::Promise<ChunkDone>> waiter{};
};

/// Result of one offloaded chunk: the updated SHA-256 state.
struct ChunkDone {
  sha256::Sha256 sha{};
  std::shared_ptr<dojio::effio::Promise<ChunkDone>> waiter{};
};

/// A borrowed registered buffer and the number of bytes read into it.
struct ChunkRead {
  dojio::RegisteredBuffer buffer{};
  std::uint64_t size = 0;
};

/// State shared by the traversal and the file fibers (single scheduler thread).
struct Shared {
  Shared(dojio::MultiActor<ChunkTask, ChunkDone>& actor_value, dojio::RegisteredMemoryPool pool_value,
         std::uint64_t pool_capacity, std::uint32_t max_in_flight)
      : actor(actor_value), pool(std::move(pool_value)), buffer_permits(pool_capacity), file_slots(max_in_flight),
        max_in_flight_value(max_in_flight) {}

  dojio::MultiActor<ChunkTask, ChunkDone>& actor;
  dojio::RegisteredMemoryPool pool;
  dojio::effio::Semaphore buffer_permits;
  dojio::effio::Semaphore file_slots;
  std::uint32_t max_in_flight_value = 0;
  std::uint64_t hashed_files = 0;
  std::uint64_t bytes_hashed = 0;
  bool failed = false;
};

/// Joins a directory path and a relative entry name with one '/'.
[[nodiscard]] std::string join_path(std::string_view directory, std::string_view name) {
  std::string path;
  path.reserve(directory.size() + name.size() + 1U);
  path.append(directory);
  if (!path.empty() && path.back() != '/') {
    path.push_back('/');
  }
  path.append(name);
  return path;
}

void report_error(Shared& state, const std::string& path, std::string_view message) {
  fmt::print(stderr, "demo_effio_sha256: {}: {}\n", path, message);
  state.failed = true;
}

/// Returns a borrowed pool buffer to the pool and releases its permit.
void release_chunk(Shared& state, ChunkRead& chunk) {
  if (chunk.buffer) {
    chunk.buffer = dojio::RegisteredBuffer{};
    state.buffer_permits.release();
  }
}

/// Reserves a permit, borrows a registered buffer and preads one chunk at offset.
[[nodiscard]] dojio::Result<ChunkRead> read_chunk(Shared& state, dojio::FileDescriptor fd, std::uint64_t offset) {
  auto permit = state.buffer_permits.acquire();
  if (!permit.has_value()) {
    return tl::unexpected(permit.error());
  }
  auto borrowed = state.pool.borrow();
  if (!borrowed.has_value()) {
    state.buffer_permits.release();
    return tl::unexpected(dojio::ErrorCode{dojio::IoError{-ENOMEM}});
  }
  auto read = dojio::effio::pread(fd, offset, std::move(*borrowed));
  if (!read.has_value()) {
    state.buffer_permits.release();
    return tl::unexpected(read.error());
  }
  return ChunkRead{std::move(read->buffer), read->size};
}

/// Hashes one regular file and prints "path checksum" on success.
void hash_file(Shared& state, const std::string& path) {
  auto opened = dojio::effio::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (!opened.has_value()) {
    report_error(state, path, dojio::detail::describe(opened.error()));
    return;
  }
  const dojio::FileDescriptor fd = opened->fd;
  sha256::Sha256 sha;
  std::uint64_t offset = 0;
  bool ok = true;

  auto current = read_chunk(state, fd, offset);
  if (!current.has_value()) {
    report_error(state, path, dojio::detail::describe(current.error()));
    ok = false;
  }

  while (ok && current->size > 0) {
    const std::uint64_t size = current->size;
    offset += size;

    if (size <= k_inline_hash_threshold) {
      sha.update(std::span<const std::byte>{current->buffer.data(), static_cast<std::size_t>(size)});
      release_chunk(state, *current);
      auto next = read_chunk(state, fd, offset);
      if (!next.has_value()) {
        report_error(state, path, dojio::detail::describe(next.error()));
        ok = false;
        break;
      }
      current = std::move(next);
      continue;
    }

    auto waiter = std::make_shared<dojio::effio::Promise<ChunkDone>>();
    ChunkTask task{};
    task.buffer = std::move(current->buffer);
    task.sha = sha;
    task.waiter = waiter;
    auto enqueued = state.actor.sender_mailbox().enqueue(std::move(task));
    if (!enqueued.has_value()) {
      state.buffer_permits.release();
      report_error(state, path, "checksum worker mailbox closed");
      ok = false;
      break;
    }

    // Overlap the next pread with hashing on a worker thread.
    auto next = read_chunk(state, fd, offset);
    auto hashed = waiter->await();
    if (!hashed.has_value()) {
      if (next.has_value()) {
        release_chunk(state, *next);
      }
      report_error(state, path, "checksum worker cancelled");
      ok = false;
      break;
    }
    sha = hashed->sha;
    if (!next.has_value()) {
      report_error(state, path, dojio::detail::describe(next.error()));
      ok = false;
      break;
    }
    current = std::move(next);
  }

  if (current.has_value() && current->size == 0) {
    release_chunk(state, *current);
  }

  if (ok) {
    const sha256::Digest digest = sha.finalize();
    const sha256::Hex hex = sha256::to_hex(digest);
    fmt::print("{} {}\n", path, std::string_view{hex.data(), hex.size()});
    state.hashed_files += 1;
    state.bytes_hashed += offset;
  }

  auto closed = dojio::effio::close(fd);
  if (!closed.has_value() && ok) {
    report_error(state, path, dojio::detail::describe(closed.error()));
  }
}

/// Recursively walks a directory and forks a hashing fiber for every regular file.
void traverse_dir(Shared& state, const std::string& directory, dojio::effio::Switch& scope) {
  auto entries = dojio::effio::opendir_generator(directory);
  if (!entries.has_value()) {
    report_error(state, directory, dojio::detail::describe(entries.error()));
    return;
  }
  for (const dojio::effio::DirEntryItem& item : *entries) {
    if (!item.entry.has_value()) {
      report_error(state, directory, dojio::detail::describe(item.entry.error()));
      return;
    }
    const dojio::DirEntry& entry = item.entry.value();
    std::string full = join_path(directory, std::string_view{entry.name.data(), entry.name.size()});
    if (entry.type == dojio::DirEntryType::Directory) {
      traverse_dir(state, full, scope);
    } else if (entry.type == dojio::DirEntryType::Regular) {
      auto slot = state.file_slots.acquire();
      if (!slot.has_value()) {
        report_error(state, full, "file slot wait cancelled");
        return;
      }
      scope.fork([&state, path = std::move(full)] {
        hash_file(state, path);
        state.file_slots.release();
      });
    }
  }
}

[[nodiscard]] std::uint32_t parse_jobs(std::uint64_t value, std::uint32_t max_jobs) {
  if (value == 0) {
    return 1;
  }
  return static_cast<std::uint32_t>(value > max_jobs ? max_jobs : value);
}

[[nodiscard]] std::uint64_t parse_pool_size(std::uint64_t value) {
  const std::uint64_t clamped = std::max<std::uint64_t>(value, k_min_pool_chunks);
  return std::min<std::uint64_t>(clamped, std::numeric_limits<std::uint16_t>::max());
}

} // namespace

int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_effio_sha256",
                           "Asynchronously SHA-256 a directory tree with effio fibers and a MultiActor pool.");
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

  const std::uint32_t cores = [] {
    const std::uint32_t detected = static_cast<std::uint32_t>(std::thread::hardware_concurrency());
    return detected == 0U ? std::uint32_t{1} : detected;
  }();
  const std::uint32_t jobs = args.count("jobs") != 0 ? parse_jobs(args["jobs"].as<std::uint64_t>(), cores) : cores;
  const std::uint32_t max_in_flight = jobs * 2U;
  const std::uint64_t pool_capacity =
      args.count("pool-size") != 0 ? parse_pool_size(args["pool-size"].as<std::uint64_t>())
                                   : std::max<std::uint64_t>(static_cast<std::uint64_t>(max_in_flight) * 2ULL, 16ULL);
  const std::string root = args["path"].as<std::string>();

  auto engine = dojio::result_or_fail(dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 1024}),
                                      "demo_effio_sha256: ring engine");
  dojio::RegisteredMemoryPool fixed_pool =
      dojio::result_or_fail(dojio::RegisteredMemoryPool::create(engine->ring(), k_chunk_size, pool_capacity),
                            "demo_effio_sha256: registered memory pool");

  dojio::MultiActorOptions actor_options;
  actor_options.min_threads = 1U;
  actor_options.nominal_threads = jobs;
  actor_options.max_threads = jobs;
  auto actor = dojio::make_multi_actor<ChunkTask, ChunkDone>(
      dojio::make_multi_mailbox<ChunkTask>(),
      [](ChunkTask task) -> ChunkDone {
        task.sha.update(std::span<const std::byte>{task.buffer.data(), static_cast<std::size_t>(task.buffer.size())});
        ChunkDone done{};
        done.sha = task.sha;
        done.waiter = std::move(task.waiter);
        return done;
      },
      actor_options);

  Shared shared{actor, std::move(fixed_pool), pool_capacity, max_in_flight};
  auto registration = actor.register_results(*engine, [&shared](dojio::RingEngine&, dojio::Result<ChunkDone> result) {
    shared.buffer_permits.release();
    if (!result.has_value()) {
      shared.failed = true;
      return;
    }
    result->waiter->resolve(std::move(*result));
  });
  if (!registration.has_value()) {
    fmt::print(stderr, "demo_effio_sha256: cannot register the result mailbox\n");
    return 1;
  }

  const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  dojio::effio::run(
      *engine,
      [&] { dojio::effio::Switch::run([&](dojio::effio::Switch& scope) { traverse_dir(shared, root, scope); }); },
      dojio::effio::SchedulerOptions{.ring = {.entries = 1024}});
  const double elapsed_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

  registration->close();
  std::fflush(stdout);
  const double mebibytes = static_cast<double>(shared.bytes_hashed) / (1024.0 * 1024.0);
  fmt::print(stderr, "demo_effio_sha256: {} files, {:.2f} MiB in {:.3f} s ({:.2f} MiB/s), {} workers\n",
             shared.hashed_files, mebibytes, elapsed_seconds, elapsed_seconds > 0.0 ? mebibytes / elapsed_seconds : 0.0,
             jobs);
  return shared.failed ? 1 : 0;
}
