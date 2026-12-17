// effio_demo_interthread: inter-thread and inter-fiber effio ping-pong demo.
//
// Demonstrates: the fiber-aware MailBox — dequeue() inside an effio fiber suspends the
// fiber on the notification eventfd through the scheduler's RingEngine instead of
// blocking the OS thread — both between two threads (two schedulers, two engines) and
// between two fibers of one scheduler.
//
// Two scenarios exchange sequence numbers through the same pair of
// MailBox<std::uint64_t> instances:
//
//  1. inter-thread: two OS threads each own a dojio::effio::run() scheduler (one
//     RingEngine and its fiber scheduler per thread); the pinger and ponger live in
//     different schedulers, so each round trip crosses two eventfds and two engines.
//
//  2. same-thread same-ring inter-fiber: one thread runs one dojio::effio::run() with
//     the pinger and ponger forked in a single Switch. MailBox::dequeue() still
//     suspends the fiber on the notification eventfd through the shared RingEngine, so
//     the fiber-aware mailbox path is exercised without any cross-thread hand-over.
//
// The per-round-trip latency is measured from just before the ping enqueue to just
// after the pong dequeue in both scenarios.
//
// usage: effio_demo_interthread [iterations=10000] [warmup=100] [--sqpoll]

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio> // for stderr
#include <cxxopts.hpp>
#include <fmt/format.h>
#include <limits>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <dojio/dojio.hpp>

namespace {

using Clock = std::chrono::steady_clock;
using Latencies = std::vector<std::int64_t>;

/// Outcome of one ping-pong scenario.
struct ScenarioResult {
  bool ok = false;
  Latencies latencies{};
  Clock::duration elapsed{};
};

/// The two mailboxes linking the pinger and the ponger, with both receivers claimed.
struct Channels {
  dojio::MailBoxSender<std::uint64_t> ping_sender;
  dojio::MailBoxReceiver<std::uint64_t> ping_receiver;
  dojio::MailBoxSender<std::uint64_t> pong_sender;
  dojio::MailBoxReceiver<std::uint64_t> pong_receiver;
};

/// Builds the ping and pong mailboxes and claims both receivers; std::nullopt when a
/// receiver is already registered.
[[nodiscard]] std::optional<Channels> make_channels() {
  auto ping_box = dojio::make_mailbox<std::uint64_t>();
  auto pong_box = dojio::make_mailbox<std::uint64_t>();
  auto ping_receiver = ping_box.receiver_mailbox();
  auto pong_receiver = pong_box.receiver_mailbox();
  if (!ping_receiver.has_value() || !pong_receiver.has_value()) {
    return std::nullopt;
  }
  return Channels{ping_box.sender_mailbox(), std::move(*ping_receiver), pong_box.sender_mailbox(),
                  std::move(*pong_receiver)};
}

/// Pinger side: sends `ping_sender` the sequence numbers 0..total and checks each echo
/// on `pong_receiver`, recording the round-trip latency of every round after the first
/// `warmup` ones.
[[nodiscard]] ScenarioResult run_pinger(dojio::MailBoxSender<std::uint64_t> ping_sender,
                                        dojio::MailBoxReceiver<std::uint64_t> pong_receiver, std::uint64_t total,
                                        std::uint64_t warmup) {
  ScenarioResult result;
  result.ok = true;
  result.latencies.reserve(static_cast<std::size_t>(total - warmup));
  const Clock::time_point start_all = Clock::now();
  for (std::uint64_t sequence = 0; sequence < total; ++sequence) {
    const Clock::time_point start = Clock::now();
    if (!ping_sender.enqueue(sequence).has_value()) {
      result.ok = false;
      break;
    }
    const auto reply = pong_receiver.dequeue();
    if (!reply.has_value() || *reply != sequence) {
      result.ok = false;
      break;
    }
    if (sequence >= warmup) {
      result.latencies.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    }
  }
  result.elapsed = Clock::now() - start_all;
  ping_sender.close();
  return result;
}

/// Ponger side: echoes every value received on `ping_receiver` back through
/// `pong_sender`.
[[nodiscard]] bool run_ponger(dojio::MailBoxSender<std::uint64_t> pong_sender,
                              dojio::MailBoxReceiver<std::uint64_t> ping_receiver, std::uint64_t total) {
  bool ok = true;
  for (std::uint64_t sequence = 0; sequence < total; ++sequence) {
    const auto item = ping_receiver.dequeue();
    if (!item.has_value() || *item != sequence || !pong_sender.enqueue(*item).has_value()) {
      ok = false;
      break;
    }
  }
  pong_sender.close();
  return ok;
}

[[nodiscard]] std::size_t percentile_index(std::size_t count, std::uint32_t percent) {
  const std::uint64_t last = static_cast<std::uint64_t>(count - 1);
  return static_cast<std::size_t>((last * percent) / 100U);
}

[[nodiscard]] double nanoseconds_to_microseconds(std::int64_t nanoseconds) {
  return static_cast<double>(nanoseconds) / 1000.0;
}

/// Prints two compact lines: the throughput and the latency distribution.
void print_stats(std::string_view title, Latencies& latencies, Clock::duration elapsed) {
  if (latencies.empty()) {
    return;
  }
  std::sort(latencies.begin(), latencies.end());
  const std::size_t count = latencies.size();
  const double elapsed_s = std::chrono::duration<double>(elapsed).count();
  const double mean_ns =
      std::accumulate(latencies.begin(), latencies.end(), 0.0,
                      [](double acc, std::int64_t value) { return acc + static_cast<double>(value); }) /
      static_cast<double>(count);
  const double round_trips_per_second = elapsed_s > 0.0 ? static_cast<double>(count) / elapsed_s : 0.0;

  fmt::print("{}: {} round trips in {:.3f} ms ({:.0f}/s)\n", title, static_cast<std::uint64_t>(count),
             elapsed_s * 1000.0, round_trips_per_second);
  fmt::print("  latency us: min {:.3f} | mean {:.3f} | p50 {:.3f} | p90 {:.3f} | p99 {:.3f} | max {:.3f}\n",
             nanoseconds_to_microseconds(latencies.front()),
             nanoseconds_to_microseconds(static_cast<std::int64_t>(mean_ns)),
             nanoseconds_to_microseconds(latencies[percentile_index(count, 50U)]),
             nanoseconds_to_microseconds(latencies[percentile_index(count, 90U)]),
             nanoseconds_to_microseconds(latencies[percentile_index(count, 99U)]),
             nanoseconds_to_microseconds(latencies.back()));
}

/// Runs the two-scheduler ping-pong: the pinger and ponger live in two different
/// effio::run() schedulers on two OS threads.
ScenarioResult run_inter_thread(std::uint64_t iterations, std::uint64_t warmup,
                                const dojio::effio::SchedulerOptions& scheduler_options) {
  const std::uint64_t total = iterations + warmup;
  auto channels = make_channels();
  if (!channels.has_value()) {
    return {};
  }
  ScenarioResult result;
  bool ponger_ok = false;
  std::thread pinger([ping_sender = channels->ping_sender, pong_receiver = std::move(channels->pong_receiver), total,
                      warmup, scheduler_options, &result]() mutable {
    const auto run_result = dojio::effio::run(scheduler_options, [&]() -> bool {
      result = run_pinger(ping_sender, std::move(pong_receiver), total, warmup);
      return result.ok;
    });
    result.ok = run_result.has_value() && *run_result && result.ok;
  });
  std::thread ponger([pong_sender = channels->pong_sender, ping_receiver = std::move(channels->ping_receiver), total,
                      scheduler_options, &ponger_ok]() mutable {
    const auto run_result = dojio::effio::run(
        scheduler_options, [&]() -> bool { return run_ponger(pong_sender, std::move(ping_receiver), total); });
    ponger_ok = run_result.has_value() && *run_result;
  });

  pinger.join();
  ponger.join();
  result.ok = result.ok && ponger_ok && result.latencies.size() == static_cast<std::size_t>(iterations);
  return result;
}

/// Runs the intra-ring ping-pong: one effio::run() on the current thread hosts both
/// the pinger and ponger fibers inside a single Switch.
ScenarioResult run_same_thread_same_ring(std::uint64_t iterations, std::uint64_t warmup,
                                         const dojio::effio::SchedulerOptions& scheduler_options) {
  const std::uint64_t total = iterations + warmup;
  auto channels = make_channels();
  if (!channels.has_value()) {
    return {};
  }
  ScenarioResult result;
  bool ponger_ok = false;
  const auto run_result = dojio::effio::run(scheduler_options, [&] {
    // state shared with the child fibers lives in this root fiber frame, which stays
    // alive until Switch::run has awaited every child
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([ping_sender = channels->ping_sender, pong_receiver = std::move(channels->pong_receiver), total, warmup,
               &result]() mutable { result = run_pinger(ping_sender, std::move(pong_receiver), total, warmup); });
      sw.fork([pong_sender = channels->pong_sender, ping_receiver = std::move(channels->ping_receiver), total,
               &ponger_ok]() mutable { ponger_ok = run_ponger(pong_sender, std::move(ping_receiver), total); });
    });
  });

  result.ok = run_result.has_value() && result.ok && ponger_ok &&
              result.latencies.size() == static_cast<std::size_t>(iterations);
  return result;
}

} // namespace

int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("effio_demo_interthread",
                           "Inter-thread and inter-fiber effio ping-pong through MailBox queues.");
  // clang-format off
  options.add_options()
      ("i,iterations", "Number of measured round trips per scenario", cxxopts::value<std::uint64_t>()->default_value("10000"), "N")
      ("w,warmup", "Number of unmeasured warmup round trips per scenario", cxxopts::value<std::uint64_t>()->default_value("100"), "N")
      ("s,sqpoll", "Enable io_uring SQ polling (requires privileges)")
      ("h,help", "Print this help and exit");
  // clang-format on
  options.parse_positional({"iterations", "warmup"});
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

  const std::uint64_t iterations = args["iterations"].as<std::uint64_t>();
  const std::uint64_t warmup = args["warmup"].as<std::uint64_t>();
  const bool sqpoll = args.count("sqpoll") != 0;
  if (iterations == 0) {
    fmt::print(stderr, "iterations must be strictly positive\n");
    return 1;
  }
  if (warmup > std::numeric_limits<std::uint64_t>::max() - iterations) {
    fmt::print(stderr, "iterations + warmup overflows uint64_t\n");
    return 1;
  }
  const dojio::effio::SchedulerOptions scheduler_options{.ring = {.entries = 64, .sqpoll = sqpoll}};

  ScenarioResult inter_thread = run_inter_thread(iterations, warmup, scheduler_options);
  if (!inter_thread.ok) {
    fmt::print(stderr, "inter-thread ping-pong failed or produced the wrong number of round trips\n");
    return 1;
  }
  print_stats("inter-thread (2 threads, 2 effio::run schedulers)", inter_thread.latencies, inter_thread.elapsed);

  ScenarioResult same_ring = run_same_thread_same_ring(iterations, warmup, scheduler_options);
  if (!same_ring.ok) {
    fmt::print(stderr, "same-thread same-ring ping-pong failed or produced the wrong number of round trips\n");
    return 1;
  }
  print_stats("same-thread same-ring (1 thread, 1 effio::run, 2 fibers)", same_ring.latencies, same_ring.elapsed);
  return 0;
}
