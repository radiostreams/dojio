// Inter-thread and inter-fiber effio ping-pong demo.
//
// Two scenarios exchange sequence numbers through pairs of MailBox<std::uint64_t>
// instances:
//
//  1. inter-thread: two OS threads each own a dojio::effio::run() scheduler (one
//     RingEngine and its fiber scheduler per thread). The pinger fiber enqueues into
//     ping_box and waits on pong_box; the ponger fiber waits on ping_box and echoes the
//     value back into pong_box. Each round trip crosses two eventfds and two schedulers.
//
//  2. same-thread same-ring inter-fiber: one thread runs one dojio::effio::run() with
//     two fibers forked in a Switch communicating through the same two MailBox
//     instances. MailBox::dequeue() still suspends the fiber on the notification eventfd
//     through the shared RingEngine, so the round trip exercises the fiber-aware
//     mailbox path without any cross-thread hand-over.
//
// Inside each effio::run, MailBox::dequeue() detects that it is called from a fiber and
// suspends that fiber on the mailbox notification eventfd through the thread's own
// RingEngine instead of blocking the OS thread. Enqueueing a value wakes the waiting
// fiber when the ring completes the eventfd read. The demo reports the per-round-trip
// latency distribution measured from just before the ping enqueue to just after the
// pong dequeue for both scenarios.
//
// usage: effio_demo_interthread [iterations=10000] [warmup=100] [--sqpoll]

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio> // for stderr
#include <cxxopts.hpp>
#include <fmt/format.h>
#include <numeric>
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

[[nodiscard]] std::size_t percentile_index(std::size_t count, std::uint32_t percent) {
  const std::uint64_t last = static_cast<std::uint64_t>(count - 1);
  return static_cast<std::size_t>((last * percent) / 100U);
}

[[nodiscard]] double nanoseconds_to_microseconds(std::int64_t nanoseconds) {
  return static_cast<double>(nanoseconds) / 1000.0;
}

void print_stats(std::string_view title, Latencies& latencies, Clock::duration elapsed) {
  if (latencies.empty()) {
    return;
  }
  std::sort(latencies.begin(), latencies.end());
  const std::size_t count = latencies.size();
  const double mean_ns = static_cast<double>(std::accumulate(latencies.begin(), latencies.end(), std::int64_t{0})) /
                         static_cast<double>(count);
  const double elapsed_s = std::chrono::duration<double>(elapsed).count();
  const double round_trips_per_second = elapsed_s > 0.0 ? static_cast<double>(count) / elapsed_s : 0.0;

  fmt::print("{}: mailbox ping-pong\n", title);
  fmt::print("  round trips : {}\n", count);
  fmt::print("  elapsed     : {:.3f} ms ({:.0f} round trips/s)\n", elapsed_s * 1000.0, round_trips_per_second);
  fmt::print("  latency min : {:.3f} us\n", nanoseconds_to_microseconds(latencies.front()));
  fmt::print("  latency mean: {:.3f} us\n", nanoseconds_to_microseconds(static_cast<std::int64_t>(mean_ns)));
  fmt::print("  latency p50 : {:.3f} us\n", nanoseconds_to_microseconds(latencies[percentile_index(count, 50U)]));
  fmt::print("  latency p90 : {:.3f} us\n", nanoseconds_to_microseconds(latencies[percentile_index(count, 90U)]));
  fmt::print("  latency p99 : {:.3f} us\n", nanoseconds_to_microseconds(latencies[percentile_index(count, 99U)]));
  fmt::print("  latency max : {:.3f} us\n", nanoseconds_to_microseconds(latencies.back()));
}

/// Runs the two-scheduler ping-pong: the pinger and ponger live in two different
/// effio::run() schedulers on two OS threads.
ScenarioResult run_inter_thread(std::uint64_t iterations, std::uint64_t warmup,
                                const dojio::effio::SchedulerOptions& scheduler_options) {
  const std::uint64_t total = iterations + warmup;
  dojio::MailBox<std::uint64_t> ping_box = dojio::make_mailbox<std::uint64_t>();
  dojio::MailBox<std::uint64_t> pong_box = dojio::make_mailbox<std::uint64_t>();
  dojio::MailBoxSender<std::uint64_t> ping_sender = ping_box.sender_mailbox();
  dojio::MailBoxSender<std::uint64_t> pong_sender = pong_box.sender_mailbox();
  auto ping_receiver = ping_box.receiver_mailbox();
  auto pong_receiver = pong_box.receiver_mailbox();
  ScenarioResult result;
  if (!ping_receiver.has_value() || !pong_receiver.has_value()) {
    return result;
  }
  result.latencies.reserve(static_cast<std::size_t>(iterations));
  bool pinger_ok = false;
  bool ponger_ok = false;
  Clock::duration pinger_elapsed{};

  std::thread pinger([ping_sender, pong_receiver = std::move(*pong_receiver), total, warmup, scheduler_options, &result,
                      &pinger_ok, &pinger_elapsed]() mutable {
    auto run_result = dojio::effio::run(scheduler_options, [&]() -> bool {
      const Clock::time_point start_all = Clock::now();
      for (std::uint64_t sequence = 0; sequence < total; ++sequence) {
        const Clock::time_point start = Clock::now();
        if (!ping_sender.enqueue(sequence).has_value()) {
          return false;
        }
        auto reply = pong_receiver.dequeue();
        if (!reply.has_value() || *reply != sequence) {
          return false;
        }
        const Clock::time_point end = Clock::now();
        if (sequence >= warmup) {
          result.latencies.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
        }
      }
      pinger_elapsed = Clock::now() - start_all;
      ping_sender.close();
      return true;
    });
    pinger_ok = run_result.has_value() && *run_result;
    ping_sender.close();
  });

  std::thread ponger(
      [pong_sender, ping_receiver = std::move(*ping_receiver), total, scheduler_options, &ponger_ok]() mutable {
        auto run_result = dojio::effio::run(scheduler_options, [&]() -> bool {
          for (std::uint64_t sequence = 0; sequence < total; ++sequence) {
            auto item = ping_receiver.dequeue();
            if (!item.has_value() || *item != sequence) {
              return false;
            }
            if (!pong_sender.enqueue(*item).has_value()) {
              return false;
            }
          }
          pong_sender.close();
          return true;
        });
        ponger_ok = run_result.has_value() && *run_result;
        pong_sender.close();
      });

  pinger.join();
  ponger.join();
  result.elapsed = pinger_elapsed;
  result.ok = pinger_ok && ponger_ok && result.latencies.size() == static_cast<std::size_t>(iterations);
  return result;
}

/// Runs the intra-ring ping-pong: one effio::run() on the current thread hosts both
/// the pinger and ponger fibers inside a single Switch; they still communicate through
/// the two MailBox instances and the shared RingEngine.
ScenarioResult run_same_thread_same_ring(std::uint64_t iterations, std::uint64_t warmup,
                                         const dojio::effio::SchedulerOptions& scheduler_options) {
  const std::uint64_t total = iterations + warmup;
  dojio::MailBox<std::uint64_t> ping_box = dojio::make_mailbox<std::uint64_t>();
  dojio::MailBox<std::uint64_t> pong_box = dojio::make_mailbox<std::uint64_t>();
  dojio::MailBoxSender<std::uint64_t> ping_sender = ping_box.sender_mailbox();
  dojio::MailBoxSender<std::uint64_t> pong_sender = pong_box.sender_mailbox();
  auto ping_receiver = ping_box.receiver_mailbox();
  auto pong_receiver = pong_box.receiver_mailbox();
  ScenarioResult result;
  if (!ping_receiver.has_value() || !pong_receiver.has_value()) {
    return result;
  }
  result.latencies.reserve(static_cast<std::size_t>(iterations));
  bool pinger_ok = false;
  bool ponger_ok = false;
  Clock::duration pinger_elapsed{};

  auto run_result = dojio::effio::run(scheduler_options, [&] {
    // state shared with the child fibers lives in this root fiber frame, which stays
    // alive until Switch::run has awaited every child
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([ping_sender, pong_receiver = std::move(*pong_receiver), total, warmup, &result, &pinger_ok,
               &pinger_elapsed]() mutable {
        const Clock::time_point start_all = Clock::now();
        bool completed = true;
        for (std::uint64_t sequence = 0; sequence < total; ++sequence) {
          const Clock::time_point start = Clock::now();
          if (!ping_sender.enqueue(sequence).has_value()) {
            completed = false;
            break;
          }
          auto reply = pong_receiver.dequeue();
          if (!reply.has_value() || *reply != sequence) {
            completed = false;
            break;
          }
          const Clock::time_point end = Clock::now();
          if (sequence >= warmup) {
            result.latencies.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
          }
        }
        pinger_elapsed = Clock::now() - start_all;
        ping_sender.close();
        pinger_ok = completed;
      });
      sw.fork([pong_sender, ping_receiver = std::move(*ping_receiver), total, &ponger_ok]() mutable {
        bool completed = true;
        for (std::uint64_t sequence = 0; sequence < total; ++sequence) {
          auto item = ping_receiver.dequeue();
          if (!item.has_value() || *item != sequence) {
            completed = false;
            break;
          }
          if (!pong_sender.enqueue(*item).has_value()) {
            completed = false;
            break;
          }
        }
        pong_sender.close();
        ponger_ok = completed;
      });
    });
  });

  result.elapsed = pinger_elapsed;
  result.ok = run_result.has_value() && pinger_ok && ponger_ok &&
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
  const dojio::effio::SchedulerOptions scheduler_options{.ring = {.entries = 64, .sqpoll = sqpoll}};

  ScenarioResult inter_thread = run_inter_thread(iterations, warmup, scheduler_options);
  if (!inter_thread.ok) {
    fmt::print(stderr, "inter-thread ping-pong failed or produced the wrong number of round trips\n");
    return 1;
  }
  print_stats("inter-thread (2 threads, 2 effio::run schedulers)", inter_thread.latencies, inter_thread.elapsed);
  fmt::print("\n");

  ScenarioResult same_ring = run_same_thread_same_ring(iterations, warmup, scheduler_options);
  if (!same_ring.ok) {
    fmt::print(stderr, "same-thread same-ring ping-pong failed or produced the wrong number of round trips\n");
    return 1;
  }
  print_stats("same-thread same-ring (1 thread, 1 effio::run, 2 fibers)", same_ring.latencies, same_ring.elapsed);
  return 0;
}
