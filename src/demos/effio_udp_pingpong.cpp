// demo_effio_udp_pingpong: UDP ping-pong through a single FiberScheduler, effio edition.
//
// Demonstrates: datagram ping-pong written as plain while loops inside fibers —
// window echo fibers running recv -> send while window ping fibers run
// stamp -> send -> recv — with structured cancellation of the idle fibers at the end.
//
// Two UDP sockets on 127.0.0.1 exchange datagrams
// through a single dojio::effio::FiberScheduler. Each datagram goes client -> server
// -> client; the demo reports the round-trip latency distribution.
//
// `window` datagrams are kept in flight per side so the round-trip latency is
// overlapped and the single engine stays busy. The whole ping-pong is written as
// plain while loops inside fibers — no mutually recursive callbacks, no SharedValue:
// `window` echo fibers run `recv -> send` on socket b while `window` ping fibers run
// `stamp -> send -> recv -> record latency` on socket a. Each datagram carries its
// own sequence number; the matching send timestamp is kept in memory and looked up
// on the reply, so one datagram's latency is not confused with the pipeline
// frontier. Once all `iterations` replies are recorded, the root fiber cancels the
// switch, which cancels the idle echo fibers' pending recv operations cleanly.
//
// usage: demo_effio_udp_pingpong [options]  (see --help; positional iterations/payload_size are accepted)

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio> // for stderr
#include <cstdlib>
#include <cstring>
#include <cxxopts.hpp>
#include <fmt/format.h>
#include <numeric>
#include <string>
#include <system_error>
#include <vector>

#include <dojio/dojio.hpp>

namespace {

using Bytes = std::vector<std::byte>;

/// Time stamp stored in a datagram to measure its own round-trip latency.
using Stamp = std::chrono::steady_clock::time_point;

/// Data shared by the fibers: the counters (and the vectors they fill). All fibers
/// run on one scheduler thread, so plain members suffice.
struct Counters {
  /// Datagrams sent so far (the pipeline frontier).
  std::int32_t started = 0;
  /// Replies received so far.
  std::int32_t completed = 0;
  std::int32_t failed = 0;
  std::vector<std::int64_t> latencies_ns;
  std::vector<Stamp> send_times;
};

/// A bound address, stored as a sockaddr_storage so it covers both IPv4 and IPv6.
struct BoundAddress {
  sockaddr_storage storage{};
  socklen_t length = 0;
};

/// Creates a UDP socket and binds it on an ephemeral loopback port through the
/// scheduler (effio::bind); fills bound with the endpoint the kernel assigned.
std::int32_t make_udp_socket(dojio::AddressFamily family, bool ipv6, BoundAddress& bound) {
  const std::int32_t fd =
      dojio::result_or_fail(dojio::create_socket(family, dojio::SocketType::Dgram, dojio::SocketProtocol::Udp,
                                                 dojio::SocketFlag::CloExec),
                            "socket")
          .value();
  const dojio::FileDescriptor dfd{fd};
  auto bound_res = ipv6 ? dojio::effio::bind(dfd, dojio::Ipv6Endpoint::loopback(0))
                        : dojio::effio::bind(dfd, dojio::Ipv4Endpoint::loopback(0));
  dojio::result_or_fail(std::move(bound_res), "bind");
  bound.length = sizeof(bound.storage);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound.storage), &bound.length) != 0) {
    fmt::print(stderr, "getsockname: {}\n", std::error_code(errno, std::system_category()).message());
    std::exit(1);
  }
  return fd;
}

} // namespace

int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_effio_udp_pingpong",
                           "Two UDP sockets on the loopback interface exchange datagrams through one FiberScheduler.");
  // clang-format off
  options.add_options()
      ("i,iterations", "Number of round trips", cxxopts::value<std::int32_t>()->default_value("10000"), "N")
      ("p,payload", "Payload size in bytes", cxxopts::value<std::int32_t>()->default_value("64"), "N")
      ("w,window", "Datagrams kept in flight per side", cxxopts::value<std::int32_t>()->default_value("64"), "N")
      ("6,ipv6", "Use the IPv6 loopback address (::1) instead of 127.0.0.1")
      ("s,sqpoll", "Enable io_uring SQ polling (requires privileges)")
      ("h,help", "Print this help and exit");
  // clang-format on
  // the historical positional form (iterations payload_size) keeps working, and the
  // options stay visible in --help
  options.parse_positional({"iterations", "payload"});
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

  const std::int32_t iterations = args["iterations"].as<std::int32_t>();
  const std::int32_t raw_payload = args["payload"].as<std::int32_t>();
  const std::int32_t window = args["window"].as<std::int32_t>();
  const bool ipv6 = args.count("ipv6") != 0;
  const bool sqpoll = args.count("sqpoll") != 0;
  constexpr std::int32_t k_min_payload = static_cast<std::int32_t>(sizeof(std::int32_t));
  constexpr std::int32_t k_max_payload = 65507;
  if (iterations <= 0 || window <= 0 || raw_payload < k_min_payload || raw_payload > k_max_payload) {
    fmt::print(stderr, "iterations and window must be positive; payload must be in [{}, {}]\n", k_min_payload,
               k_max_payload);
    return 1;
  }
  const std::uint64_t payload_size = static_cast<std::uint64_t>(raw_payload);
  const dojio::AddressFamily family = ipv6 ? dojio::AddressFamily::Inet6 : dojio::AddressFamily::Inet;

  Counters counters;
  counters.latencies_ns.resize(static_cast<std::size_t>(iterations));
  counters.send_times.resize(static_cast<std::size_t>(iterations));

  std::int32_t a = -1;
  std::int32_t b = -1;
  const auto t_start = std::chrono::steady_clock::now();
  auto run_res = dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 1024, .sqpoll = sqpoll}}, [&] {
    BoundAddress addr_a{};
    BoundAddress addr_b{};
    a = make_udp_socket(family, ipv6, addr_a);
    b = make_udp_socket(family, ipv6, addr_b);
    // connect both sockets so the Send/Recv operations can be used
    if (::connect(a, reinterpret_cast<const sockaddr*>(&addr_b.storage), addr_b.length) != 0 ||
        ::connect(b, reinterpret_cast<const sockaddr*>(&addr_a.storage), addr_a.length) != 0) {
      fmt::print(stderr, "connect: {}\n", std::error_code(errno, std::system_category()).message());
      std::exit(1);
    }

    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      // echo side: `window` fibers looping recv -> send on b until cancelled
      for (std::int32_t i = 0; i < window; ++i) {
        sw.fork([&, fd = dojio::FileDescriptor{b}] {
          Bytes buf(static_cast<std::size_t>(payload_size));
          while (!sw.is_cancelled()) {
            auto recvd = dojio::effio::recv(fd, std::move(buf));
            if (!recvd.has_value() || recvd->size != payload_size) {
              if (!sw.is_cancelled()) {
                counters.failed += 1;
              }
              return;
            }
            buf = std::move(recvd->buffer);
            auto sent = dojio::effio::send(fd, std::move(buf));
            if (!sent.has_value() || sent->size != payload_size) {
              if (!sw.is_cancelled()) {
                counters.failed += 1;
              }
              return;
            }
            buf = std::move(sent->buffer);
          }
        });
      }
      // ping side: `min(window, iterations)` fibers, each running send -> recv
      // chains; every datagram carries its own sequence number
      const std::int32_t start_chains = std::min(window, iterations);
      for (std::int32_t i = 0; i < start_chains; ++i) {
        sw.fork([&, fd = dojio::FileDescriptor{a}] {
          Bytes buf(static_cast<std::size_t>(payload_size));
          while (counters.started < iterations && counters.completed < iterations) {
            const std::int32_t seq = counters.started;
            counters.started += 1;
            counters.send_times[static_cast<std::size_t>(seq)] = std::chrono::steady_clock::now();
            std::memcpy(buf.data(), &seq, sizeof(seq));
            auto sent = dojio::effio::send(fd, std::move(buf));
            if (!sent.has_value() || sent->size != payload_size) {
              counters.failed += 1;
              return;
            }
            buf = std::move(sent->buffer);
            auto recvd = dojio::effio::recv(fd, std::move(buf));
            if (!recvd.has_value() || recvd->size != payload_size) {
              counters.failed += 1;
              return;
            }
            buf = std::move(recvd->buffer);
            std::int32_t reply_seq = 0;
            std::memcpy(&reply_seq, buf.data(), sizeof(reply_seq));
            if (reply_seq < 0 || reply_seq >= iterations || counters.completed >= iterations) {
              counters.failed += 1;
              return;
            }
            const auto now = std::chrono::steady_clock::now();
            counters.latencies_ns[static_cast<std::size_t>(counters.completed)] =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now - counters.send_times[static_cast<std::size_t>(reply_seq)])
                    .count();
            counters.completed += 1;
          }
        });
      }
      // root fiber: wait until every reply arrived, then cancel the idle echo fibers
      while (counters.completed < iterations && counters.failed == 0) {
        dojio::effio::yield();
      }
      sw.cancel();
    });
  });
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_start).count();

  if (a >= 0) {
    ::close(a);
  }
  if (b >= 0) {
    ::close(b);
  }

  if (!run_res.has_value() || counters.failed != 0 || counters.completed != iterations) {
    fmt::print(stderr, "{} round trips completed, {} failed\n", counters.completed, counters.failed);
    return 1;
  }

  std::vector<std::int64_t>& latencies_ns = counters.latencies_ns;
  std::sort(latencies_ns.begin(), latencies_ns.end());
  const std::int64_t min = latencies_ns.front();
  const std::int64_t max = latencies_ns.back();
  const std::uint64_t lat_count = static_cast<std::uint64_t>(latencies_ns.size());
  const std::int64_t p50 = latencies_ns[static_cast<std::size_t>(lat_count / 2)];
  const std::int64_t p99 = latencies_ns[static_cast<std::size_t>((lat_count * 99) / 100)];
  const double avg = std::accumulate(latencies_ns.begin(), latencies_ns.end(), 0.0) / static_cast<double>(lat_count);

  const double wall_s = static_cast<double>(elapsed) / 1e9;
  const double round_trips_per_second = static_cast<double>(counters.completed) / wall_s;
  fmt::print("dojio effio UDP ping-pong: {} round trips, {} B payload, window {}, sqpoll {}\n", counters.completed,
             payload_size, window, sqpoll ? "on" : "off");
  fmt::print("  rtt us: min {:.3f} | avg {:.3f} | p50 {:.3f} | p99 {:.3f} | max {:.3f} | {:.0f} round trips/s "
             "({:.2f} MiB/s) in {:.3f} s\n",
             static_cast<double>(min) / 1e3, avg / 1e3, static_cast<double>(p50) / 1e3, static_cast<double>(p99) / 1e3,
             static_cast<double>(max) / 1e3, round_trips_per_second,
             round_trips_per_second * (2.0 * static_cast<double>(payload_size)) / (1024.0 * 1024.0), wall_s);
  return 0;
}
