// demo_effio_sha256: recursive streaming SHA-256 of a directory tree, effio edition.
//
// Purpose: show how a real asynchronous pipeline is written in direct style with
// dojio::effio. There are no callbacks, state machines, Promise objects or manual ring
// registrations in the hashing path: each regular file is simply a fiber that reads,
// offloads and awaits in sequence.
//
// Architecture:
//   - The root fiber walks the directory recursively with opendir_generator. Every
//     regular file acquires a file slot (bounded by max_in_flight) and forks one hashing
//     fiber in the enclosing Switch.
//   - Each file fiber opens the file, streams 1 MiB chunks with fixed-buffer preads from
//     a RegisteredMemoryPool, and updates SHA-256 incrementally, so arbitrarily large
//     files never need to fit in memory.
//   - Chunks larger than 16 KiB are offloaded to a dojio::MultiActor worker pool. Every
//     task carries the reply MailBoxSender of the owning file fiber; the worker publishes
//     the updated SHA-256 state as a Result<ChunkDone> into that mailbox. The fiber then
//     calls receiver.dequeue(), which yields transparently until its own result arrives.
//   - While a chunk is hashed on a worker, the fiber already issues the next pread; this
//     overlaps I/O and CPU hashing. Chunks at or below 16 KiB are hashed inline to avoid
//     a cross-thread mailbox round-trip on directories full of tiny files.
//   - Each reply mailbox is created once with dojio::effio::register_mailbox() and
//     recycled through a small pool bounded by max_in_flight, avoiding a per-file eventfd
//     allocation while still giving every in-flight fiber a dedicated reply channel.
//   - Two effio semaphores bound the number of open files and borrowed registered
//     buffers. A buffer permit is released as soon as its chunk left the fiber: either
//     returned to the pool, or handed to a worker, which returns it when it destroys the
//     task (including an abandoned task whose reply was never consumed). A file fiber
//     holds one chunk while it is hashed and a second one for the overlapped pread, so
//     the number of in-flight files is additionally capped by
//     pool_capacity / k_min_pool_chunks: with fewer chunks than that, every fiber would
//     hold one permit and wait forever for a second one.
//
// Safety: file opens use O_NOFOLLOW and the traversal hashes only regular directory
// entries, so symlinks are never followed while checksumming. Errors are reported to
// stderr and make the process exit non-zero; stdout stays a machine-readable
// "path checksum" listing.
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
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <dojio/dojio.hpp>

namespace {

/// Size of one streamed chunk: 1 MiB.
inline constexpr std::uint64_t k_chunk_size = 1024ULL * 1024ULL;
/// Chunks at or below 16 KiB are hashed inline instead of crossing the worker mailbox.
inline constexpr std::uint64_t k_inline_hash_threshold = 16ULL * 1024ULL;
/// Minimum registered pool capacity: double buffering needs two chunks per file.
inline constexpr std::uint64_t k_min_pool_chunks = 2;

/// Result of one offloaded chunk: the updated SHA-256 state.
struct ChunkDone {
  sha256::Sha256 sha{};
};

/// One offloaded chunk: its fixed buffer and the running hash state.
struct ChunkTask {
  dojio::RegisteredBuffer buffer;
  sha256::Sha256 sha;
};

/// Result delivered to a file's reply mailbox for one offloaded chunk.
using ChunkResult = dojio::Result<ChunkDone>;

/// The two ends of one file's reply mailbox.
struct ReplyChannel {
  dojio::MailBoxSender<ChunkResult> sender;
  dojio::MailBoxReceiver<ChunkResult> receiver;
};

/// A borrowed registered buffer and the number of bytes read into it.
struct ChunkRead {
  dojio::RegisteredBuffer buffer{};
  std::uint64_t size = 0;
};

/// Creates one reply mailbox and splits it into its sender and receiver ends.
[[nodiscard]] ReplyChannel make_reply_channel() {
  auto [sender, receiver] = dojio::effio::register_mailbox(dojio::make_mailbox<ChunkResult>());
  return ReplyChannel{std::move(sender), std::move(receiver)};
}

/// State shared by the traversal and the file fibers (single scheduler thread). Holds
/// the worker pool, the registered buffer pool, the semaphores and the recycled reply
/// mailbox pool; replies are indexed by a small integer lease so no fiber owns a raw
/// mailbox pointer.
struct Shared {
  Shared(dojio::MultiActor<ChunkTask, ChunkDone>& actor_value, dojio::RegisteredMemoryPool pool_value,
         std::uint64_t pool_capacity, std::uint32_t max_in_flight)
      : actor(actor_value), pool(std::move(pool_value)), buffer_permits(pool_capacity), file_slots(max_in_flight) {
    // One reusable reply channel per concurrent file slot: creating them once avoids
    // an eventfd / mailbox allocation per medium or large file.
    replies.reserve(static_cast<std::size_t>(max_in_flight));
    free_replies.reserve(static_cast<std::size_t>(max_in_flight));
    for (std::uint32_t index = max_in_flight; index > 0; --index) {
      replies.push_back(make_reply_channel());
      free_replies.push_back(index - 1U);
    }
  }

  /// Takes a reply channel from the pool for the calling fiber.
  [[nodiscard]] std::uint32_t acquire_reply_channel() {
    dojio::enforce_invariant(!free_replies.empty());
    const std::uint32_t index = free_replies.back();
    free_replies.pop_back();
    return index;
  }

  /// Returns a reply channel to the pool once every worker reply was consumed.
  void release_reply_channel(std::uint32_t index) { free_replies.push_back(index); }

  /// Returns a reply channel whose last offloaded task was abandoned before its reply was
  /// consumed. That worker may still publish afterwards, so the lease is handed back with
  /// a fresh mailbox: a stale result must never be read as the next file's checksum. The
  /// old mailbox stays alive through the sender copy held by the abandoned task and is
  /// released once the worker is done with it.
  void discard_reply_channel(std::uint32_t index) {
    replies[index] = make_reply_channel();
    free_replies.push_back(index);
  }

  dojio::MultiActor<ChunkTask, ChunkDone>& actor; ///< checksum worker pool
  dojio::RegisteredMemoryPool pool;               ///< borrowed pool for fixed-buffer preads
  dojio::effio::Semaphore buffer_permits;         ///< one permit per pool chunk
  dojio::effio::Semaphore file_slots;             ///< bounds concurrently open files
  std::vector<ReplyChannel> replies;              ///< reusable per-file reply mailboxes
  std::vector<std::uint32_t> free_replies;        ///< indices of currently unused replies
  std::uint64_t hashed_files = 0;                 ///< files successfully hashed
  std::uint64_t bytes_hashed = 0;                 ///< total bytes hashed
  bool failed = false;                            ///< true once any error was reported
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

/// Reports one path-scoped error on stderr and latches the process failure flag.
/// @param state shared demo state whose failure flag is set
/// @param path path being processed when the error occurred
/// @param message human-readable error description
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
/// The fiber yields while the semaphore permit or the registered buffer is unavailable
/// and while the pread is in flight. On failure, every already-acquired resource (the
/// permit and the borrowed buffer) is released before returning.
/// @param state shared demo state owning the permits and the pool
/// @param fd open file descriptor to read from
/// @param offset absolute file offset of the chunk
/// @return the borrowed buffer and byte count read, or the error/Cancelled code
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
///
/// Streams the file chunk by chunk. Small chunks are hashed inline; large chunks are
/// offloaded to the MultiActor with this file's reply mailbox sender, and the next pread
/// is submitted before awaiting the worker result to overlap I/O and hashing. The fiber
/// yields only in effio I/O calls and in reply receiver dequeue().
///
/// On return the file descriptor is closed (asynchronously), any reply channel lease is
/// returned to the pool, and errors have been reported through report_error(). The
/// function posts no result and has no preconditions beyond a readable path; missing
/// files and I/O failures are reported and skipped.
/// @param state shared demo state (worker pool, buffer pool, counters)
/// @param path regular file path to hash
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
  std::optional<std::uint32_t> reply_index;
  // True while a task carrying this file's reply sender is in the worker pool and its
  // reply was not consumed yet: the lease can then not be recycled as-is.
  bool reply_pending = false;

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

    if (!reply_index.has_value()) {
      reply_index = state.acquire_reply_channel();
    }
    ChunkTask task{.buffer = std::move(current->buffer), .sha = sha};
    auto enqueued = state.actor.try_enqueue(std::move(task), state.replies[*reply_index].sender);
    if (!enqueued.has_value() || !*enqueued) {
      state.buffer_permits.release();
      report_error(state, path, "checksum worker mailbox closed");
      ok = false;
      break;
    }
    reply_pending = true;

    // Overlap the next pread with hashing on a worker thread, then yield until the
    // worker publishes the updated hash state into this file's reply mailbox.
    auto next = read_chunk(state, fd, offset);
    auto hashed = state.replies[*reply_index].receiver.dequeue();
    // The worker owns the chunk from the moment the task was accepted, so its permit is
    // released whatever the reply says: leaking it would let a single cancelled file
    // shrink the pool for every later file (the buffer itself returns to the pool when
    // the worker destroys the abandoned task).
    state.buffer_permits.release();
    if (!hashed.has_value() || !hashed->has_value()) {
      if (next.has_value()) {
        release_chunk(state, *next);
      }
      report_error(state, path, "checksum worker cancelled");
      ok = false;
      break;
    }
    reply_pending = false;
    sha = (*hashed)->sha;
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

  if (reply_index.has_value()) {
    if (reply_pending) {
      state.discard_reply_channel(*reply_index);
    } else {
      state.release_reply_channel(*reply_index);
    }
  }

  auto closed = dojio::effio::close(fd);
  if (!closed.has_value() && ok) {
    report_error(state, path, dojio::detail::describe(closed.error()));
  }
}

/// Recursively walks a directory and forks a hashing fiber for every regular file.
/// Symlinks and other non-regular entries are skipped. A file slot is acquired before
/// forking so the number of live hashing fibers stays bounded; the fiber releases its
/// slot when hash_file() returns. Directory read errors are reported and stop that
/// subtree, while other files already forked continue.
/// @param state shared demo state
/// @param directory directory path to enumerate recursively
/// @param scope enclosing structured-concurrency scope owning the forked fibers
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

/// Parses the --jobs value, mapping 0 to 1 and clamping to max_jobs.
/// @param value requested worker count
/// @param max_jobs detected hardware concurrency cap
/// @return worker count in [1, max_jobs]
[[nodiscard]] std::uint32_t parse_jobs(std::uint64_t value, std::uint32_t max_jobs) {
  if (value == 0) {
    return 1;
  }
  return static_cast<std::uint32_t>(value > max_jobs ? max_jobs : value);
}

/// Clamps the registered pool capacity to the io_uring fixed-buffer index range and to
/// the double-buffering minimum.
/// @param value requested pool capacity in 1 MiB chunks
/// @return capacity in [k_min_pool_chunks, uint16 max]
[[nodiscard]] std::uint64_t parse_pool_size(std::uint64_t value) {
  const std::uint64_t clamped = std::max<std::uint64_t>(value, k_min_pool_chunks);
  return std::min<std::uint64_t>(clamped, std::numeric_limits<std::uint16_t>::max());
}

/// Derives the number of concurrently open file fibers from the worker count and the
/// registered pool capacity, so that the buffer permits can never deadlock.
/// @param jobs checksum worker count
/// @param pool_capacity registered chunk pool capacity in 1 MiB chunks
/// @return in-flight file count in [1, jobs * 2]
[[nodiscard]] std::uint32_t derive_max_in_flight(std::uint32_t jobs, std::uint64_t pool_capacity) {
  const std::uint64_t from_pool = pool_capacity / k_min_pool_chunks;
  const std::uint64_t wanted = static_cast<std::uint64_t>(jobs) * 2ULL;
  return static_cast<std::uint32_t>(std::max<std::uint64_t>(std::min<std::uint64_t>(from_pool, wanted), 1ULL));
}

} // namespace

/// Command-line entry point: parses options, creates the ring, registered pool and
/// MultiActor, then runs the fiber traversal until every file fiber finished. Returns 0
/// on success and 1 when arguments or any file operation failed.
int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_effio_sha256",
                           "Asynchronously SHA-256 a directory tree with effio fibers and a worker pool.");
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
  const std::uint64_t pool_capacity = args.count("pool-size") != 0
                                          ? parse_pool_size(args["pool-size"].as<std::uint64_t>())
                                          : std::max<std::uint64_t>(static_cast<std::uint64_t>(jobs) * 4ULL, 16ULL);
  // See derive_max_in_flight(): a file fiber holds one chunk while it is hashed and a
  // second one for the overlapped pread, so the in-flight file count is bound by the pool
  // capacity as well as by the worker count. Without the pool bound a small --pool-size
  // would leave every fiber holding one permit and blocked forever on its second one.
  const std::uint32_t max_in_flight = derive_max_in_flight(jobs, pool_capacity);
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
  // The checksum pool is owned through a BoxPtr so that it can be torn down explicitly at
  // the end of main(): the workers are stopped and joined BEFORE the reply mailboxes of
  // `shared` are destroyed, so no worker can still be publishing into a mailbox that is
  // going away (the async twin demo keeps the same order).
  auto checksum = [](ChunkTask task) -> ChunkDone {
    task.sha.update(std::span<const std::byte>{task.buffer.data(), static_cast<std::size_t>(task.buffer.size())});
    ChunkDone done{};
    done.sha = task.sha;
    return done;
  };
  auto actor = dojio::BoxPtr<dojio::MultiActor<ChunkTask, ChunkDone>>::make(
      dojio::make_multi_actor<ChunkTask, ChunkDone>(checksum, actor_options));

  Shared shared{*actor, std::move(fixed_pool), pool_capacity, max_in_flight};
  // Unwinding guard: ~Shared destroys the reply mailboxes, so the workers must be stopped
  // and joined first on every exit path, including the one where effio::run() rethrows a
  // file fiber's exception. Declared after `shared` so it is destroyed before it; the
  // explicit actor.reset() below makes the normal path self-documenting (reset() is
  // idempotent).
  struct JoinWorkersFirst {
    dojio::BoxPtr<dojio::MultiActor<ChunkTask, ChunkDone>>& actor;
    ~JoinWorkersFirst() { actor.reset(); }
  };
  JoinWorkersFirst join_workers_first{actor};
  const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  dojio::effio::run(
      *engine,
      [&] { dojio::effio::Switch::run([&](dojio::effio::Switch& scope) { traverse_dir(shared, root, scope); }); },
      dojio::effio::SchedulerOptions{.ring = {.entries = 1024}});
  const double elapsed_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

  actor->close();

  std::fflush(stdout);
  const double mebibytes = static_cast<double>(shared.bytes_hashed) / (1024.0 * 1024.0);
  fmt::print(stderr, "demo_effio_sha256: {} files, {:.2f} MiB in {:.3f} s ({:.2f} MiB/s), {} workers\n",
             shared.hashed_files, mebibytes, elapsed_seconds, elapsed_seconds > 0.0 ? mebibytes / elapsed_seconds : 0.0,
             jobs);
  // Stops and joins the workers while the reply mailboxes are still alive (see the
  // BoxPtr comment above); ~Shared then destroys them at the end of main().
  actor.reset();
  return shared.failed ? 1 : 0;
}
