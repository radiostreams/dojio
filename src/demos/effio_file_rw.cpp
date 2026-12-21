// demo_effio_file_rw: serial vs concurrent file-write demo, effio edition.
//
// Demonstrates: direct-style (stackful) asynchronous I/O — 40 fibers each running plain
// sequential open -> pwrite -> fsync -> close code on one FiberScheduler, with no
// nested callbacks, versus the same workload with blocking POSIX calls.
//
// Creates <base>/test_demo_file_rw/serial/ with 40 files of 16 MiB using classical
// blocking POSIX open/write/fsync/close, one file after another. Then creates
// <base>/test_demo_file_rw/async/ with the same 40 files from 40 fibers running on
// one dojio::effio::FiberScheduler: every fiber is plain sequential code
// (open -> pwrite -> fsync -> close), suspended transparently on the RingEngine
// while its operation is in flight — no nested callbacks. Every file is written from
// its own 16 MiB buffer, the 40 buffers being pre-filled with a deterministic
// Mersenne twister. The demo reports the wall-clock time of both runs and removes
// the test directory afterwards.
//
// usage: demo_effio_file_rw [options]  (see --help; positional base_directory is accepted)

#include "demo_common.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio> // for stderr
#include <cstdlib>
#include <cxxopts.hpp>
#include <filesystem>
#include <fmt/format.h>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <dojio/dojio.hpp>

namespace {

/// Number of files written in each directory.
inline constexpr std::int32_t k_file_count = 40;
/// Size of one file (and of its payload buffer): 16 MiB.
inline constexpr std::uint64_t k_file_size = 16ULL * 1024ULL * 1024ULL;
/// Fixed seed so that the payload of every run is reproducible.
inline constexpr std::uint32_t k_random_seed = 0x5eed1234U;

/// Name of the index-th file of a run.
std::string file_name(std::int32_t index) { return fmt::format("file_{:04d}.bin", index); }

/// Reports a failed serial step on path (with the current errno) and terminates.
[[noreturn]] void fail_serial(std::string_view operation, const std::string& path) {
  fmt::print(stderr, "serial: {} {}: {}\n", operation, path, std::error_code(errno, std::system_category()).message());
  std::exit(1);
}

/// Writes the k_file_count files sequentially with blocking POSIX calls and
/// returns the elapsed wall-clock time.
std::chrono::nanoseconds run_serial(const std::filesystem::path& directory,
                                    const std::vector<std::vector<std::byte>>& buffers) {
  const auto start = std::chrono::steady_clock::now();
  for (std::int32_t i = 0; i < k_file_count; ++i) {
    const std::string path = (directory / file_name(i)).string();
    const std::int32_t fd = static_cast<std::int32_t>(
        ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, static_cast<mode_t>(0644)));
    if (fd < 0) {
      fail_serial("open", path);
    }
    if (!dojio::demo::write_all_blocking(fd, buffers[static_cast<std::size_t>(i)])) {
      fail_serial("write", path);
    }
    if (::fsync(fd) != 0) {
      fail_serial("fsync", path);
    }
    if (::close(fd) != 0) {
      fail_serial("close", path);
    }
  }
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start);
}

/// Counters shared by the fibers of the concurrent run (single scheduler thread, so
/// plain integers suffice: a fiber only ever runs between suspensions).
struct Counters {
  std::int32_t completed = 0;
  std::int32_t failed = 0;
};

/// Writes the k_file_count files concurrently on one FiberScheduler: 40 fibers, each
/// running the sequential open -> pwrite -> fsync -> close chain. Returns the
/// elapsed wall-clock time.
std::chrono::nanoseconds run_async(const std::filesystem::path& directory,
                                   std::vector<std::vector<std::byte>> buffers) {
  Counters counters;
  const auto flags =
      dojio::OpenFlag::write | dojio::OpenFlag::create | dojio::OpenFlag::truncate | dojio::OpenFlag::no_follow;
  const auto mode = dojio::k_default_file_mode;

  const auto start = std::chrono::steady_clock::now();
  auto run_res = dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 256}}, [&] {
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      for (std::int32_t i = 0; i < k_file_count; ++i) {
        const std::string path = (directory / file_name(i)).string();
        sw.fork([&, i, path, payload = std::move(buffers[static_cast<std::size_t>(i)])]() mutable {
          auto opened = dojio::effio::open(path, flags, mode);
          if (!opened.has_value()) {
            counters.failed += 1;
            fmt::print(stderr, "async: open file {}: {}\n", i, dojio::describe(opened.error()));
            return;
          }
          const dojio::FileDescriptor fd = opened->fd;

          auto written = dojio::effio::pwrite(fd, 0, std::move(payload));
          if (!written.has_value() || written->size != k_file_size) {
            counters.failed += 1;
            fmt::print(stderr, "async: write file {}\n", i);
            static_cast<void>(dojio::effio::close(fd));
            return;
          }

          auto synced = dojio::effio::fsync(fd);
          if (!synced.has_value()) {
            counters.failed += 1;
            fmt::print(stderr, "async: fsync file {}\n", i);
            static_cast<void>(dojio::effio::close(fd));
            return;
          }

          auto closed = dojio::effio::close(fd);
          if (!closed.has_value()) {
            counters.failed += 1;
            return;
          }
          counters.completed += 1;
        });
      }
    });
  });
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start);

  if (!run_res.has_value() || counters.failed != 0 || counters.completed != k_file_count) {
    fmt::print(stderr, "async: {} files completed, {} failed\n", counters.completed, counters.failed);
    std::exit(1);
  }
  return elapsed;
}

} // namespace

int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_effio_file_rw",
                           "Blocking POSIX file writes versus concurrent fiber writes of 40 files.");
  // clang-format off
  options.add_options()
      ("b,base", "Base directory the test files are written to", cxxopts::value<std::string>()->default_value("/tmp"), "DIR")
      ("h,help", "Print this help and exit");
  // clang-format on
  // the historical positional form (base_directory) keeps working, and the option
  // stays visible in --help
  options.parse_positional({"base"});
  options.show_positional_help();

  cxxopts::ParseResult args;
  if (const auto exit_code = dojio::demo::parse_cli_options(options, argc, argv, args); exit_code.has_value()) {
    return *exit_code;
  }

  const std::filesystem::path base = args["base"].as<std::string>();
  const std::filesystem::path root = base / "test_demo_file_rw";
  const std::filesystem::path serial_dir = root / "serial";
  const std::filesystem::path async_dir = root / "async";

  if (!dojio::demo::reset_directory(serial_dir) || !dojio::demo::reset_directory(async_dir)) {
    fmt::print(stderr, "cannot create test directories under {}\n", root.string());
    return 1;
  }

  std::vector<std::vector<std::byte>> buffers(static_cast<std::size_t>(k_file_count),
                                              std::vector<std::byte>(static_cast<std::size_t>(k_file_size)));
  std::mt19937 rng{k_random_seed};
  for (auto& buffer : buffers) {
    dojio::demo::fill_random(buffer, rng);
  }

  fmt::print("dojio effio file write: {} files x {} MiB under {}\n", k_file_count, k_file_size / (1024ULL * 1024ULL),
             root.string());

  const auto serial_time = run_serial(serial_dir, buffers);
  const auto async_time = run_async(async_dir, std::move(buffers));

  const double mib = static_cast<double>(k_file_count) * static_cast<double>(k_file_size) / (1024.0 * 1024.0);
  const double serial_s = static_cast<double>(serial_time.count()) / 1e9;
  const double async_s = static_cast<double>(async_time.count()) / 1e9;
  const double serial_mib_s = serial_s > 0.0 ? mib / serial_s : 0.0;
  const double async_mib_s = async_s > 0.0 ? mib / async_s : 0.0;
  const double speedup = async_s > 0.0 ? serial_s / async_s : 0.0;
  fmt::print("  serial (blocking) {:8.3f} s ({:8.1f} MiB/s) | async (fibers) {:8.3f} s ({:8.1f} MiB/s) | speedup "
             "{:.2f}x\n",
             serial_s, serial_mib_s, async_s, async_mib_s, speedup);

  std::error_code error;
  std::filesystem::remove_all(root, error);
  fmt::print("  removed {}\n", root.string());
  return 0;
}
