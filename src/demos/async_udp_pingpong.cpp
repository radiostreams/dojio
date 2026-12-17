// demo_async_udp_pingpong: UDP ping-pong through a single RingEngine, callback edition.
//
// Demonstrates: send_to / recv_from datagram operations on one engine, with a window
// of in-flight datagrams and per-datagram latency measurement.
//
// Two UDP sockets on 127.0.0.1 exchange datagrams through a
// single dojio::RingEngine. Each datagram goes client -> server -> client; the demo
// reports the round-trip latency distribution.
//
// `window` datagrams are kept in flight per side so the round-trip latency is
// overlapped and the single engine stays busy. Each datagram carries its own sequence
// number; the matching send timestamp is kept in memory and looked up on the reply, so
// one datagram's latency is not confused with the pipeline frontier. Note that the
// timestamp is taken when the send is submitted, so with window > 1 the reported
// latency also includes the time the datagram waits behind the other in-flight sends
// (roughly window / throughput). A UDP datagram keeps its boundaries, so - unlike a TCP
// stream - several receives can safely be armed at once.
//
// usage: demo_async_udp_pingpong [options]  (see --help; positional iterations/payload_size are accepted)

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
using RecvResult = dojio::RecvResult<Bytes>;
using SendResult = dojio::SendResult<Bytes>;

/// Time stamp stored in a datagram to measure its own round-trip latency.
using Stamp = std::chrono::steady_clock::time_point;

/// Data shared by every completion callback: the counters (and the vectors they fill).
struct Counters {
  /// Datagrams handed to the engine so far (the pipeline frontier).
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

/// Creates and binds a UDP socket on an ephemeral loopback port through the engine.
/// Fills bound with the endpoint the kernel assigned.
std::int32_t make_udp_socket(dojio::RingEngine& engine, dojio::AddressFamily family, bool ipv6, BoundAddress& bound) {
  const std::int32_t fd =
      dojio::result_or_fail(dojio::create_socket(family, dojio::SocketType::Dgram, dojio::SocketProtocol::Udp),
                            "socket")
          .value();
  // bind through the RingEngine (IORING_OP_BIND on a recent kernel, inline bind(2) otherwise) to an
  // ephemeral loopback port
  dojio::BindOp bind_op = ipv6 ? dojio::bind(dojio::FileDescriptor{fd}, dojio::Ipv6Endpoint::loopback(0))
                               : dojio::bind(dojio::FileDescriptor{fd}, dojio::Ipv4Endpoint::loopback(0));
  engine.submit(std::move(bind_op), [](dojio::RingEngine&, dojio::Result<dojio::BindResult> r) {
    dojio::result_or_fail(std::move(r), "bind");
  });
  engine.process(dojio::RingEngine::ProcessMode::Batch);
  bound.length = sizeof(bound.storage);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound.storage), &bound.length) != 0) {
    fmt::print(stderr, "getsockname: {}\n", std::error_code(errno, std::system_category()).message());
    std::exit(1);
  }
  return fd;
}

// The ping-pong is a cycle of operations, each handing its buffer to the next step
// through the completion result. fd is passed by value (a descriptor is four bytes)
// and the engine is the first callback parameter, so nothing else needs to be carried.

void echo_b_recv(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::uint64_t payload_size,
                 dojio::SharedValue<Counters> counters, Bytes recv_buf, Bytes send_buf);

/// b -> a: sends the reply, then arms the next receive on b.
void echo_b_send(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::uint64_t payload_size,
                 dojio::SharedValue<Counters> counters, Bytes send_buf, Bytes recv_buf) {
  ring.submit(dojio::send(fd, std::move(send_buf)), [fd, payload_size, counters, recv_buf = std::move(recv_buf)](
                                                        dojio::RingEngine& r, dojio::Result<SendResult> res) mutable {
    if (!res.has_value() || res->size != payload_size) {
      counters->failed += 1;
      r.request_stop();
      return;
    }
    echo_b_recv(r, fd, payload_size, std::move(counters), std::move(recv_buf), std::move(res->buffer));
  });
}

/// a -> b: receives the request, then echoes it back on b.
void echo_b_recv(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::uint64_t payload_size,
                 dojio::SharedValue<Counters> counters, Bytes recv_buf, Bytes send_buf) {
  ring.submit(dojio::recv(fd, std::move(recv_buf)), [fd, payload_size, counters, send_buf = std::move(send_buf)](
                                                        dojio::RingEngine& r, dojio::Result<RecvResult> res) mutable {
    if (!res.has_value() || res->size != payload_size) {
      counters->failed += 1;
      r.request_stop();
      return;
    }
    // echo the datagram that was just received; keep the spare buffer for the next recv
    echo_b_send(r, fd, payload_size, std::move(counters), std::move(res->buffer), std::move(send_buf));
  });
}

void ping_a_send(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::uint64_t payload_size, std::int32_t iterations,
                 dojio::SharedValue<Counters> counters, Bytes send_buf, Bytes recv_buf);

/// b -> a: receives the reply, records the round-trip latency, then arms the next send.
void ping_a_recv(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::uint64_t payload_size, std::int32_t iterations,
                 dojio::SharedValue<Counters> counters, Bytes recv_buf, Bytes send_buf) {
  ring.submit(dojio::recv(fd, std::move(recv_buf)), [fd, payload_size, iterations, counters,
                                                     send_buf = std::move(send_buf)](
                                                        dojio::RingEngine& r, dojio::Result<RecvResult> res) mutable {
    if (!res.has_value() || res->size != payload_size) {
      counters->failed += 1;
      r.request_stop();
      return;
    }
    // the datagram carries its own sequence number: look up when that send was stamped
    std::int32_t seq = 0;
    std::memcpy(&seq, res->buffer.data(), sizeof(seq));
    if (seq < 0 || seq >= iterations || counters->completed >= iterations) {
      counters->failed += 1;
      r.request_stop();
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    counters->latencies_ns[static_cast<std::size_t>(counters->completed)] =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - counters->send_times[static_cast<std::size_t>(seq)])
            .count();
    counters->completed += 1;
    if (counters->started < iterations) {
      ping_a_send(r, fd, payload_size, iterations, std::move(counters), std::move(send_buf), std::move(res->buffer));
    } else if (counters->completed >= iterations) {
      r.request_stop();
    }
  });
}

/// a -> b: stamps the send time, sends the sequence number, then arms the matching receive.
void ping_a_send(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::uint64_t payload_size, std::int32_t iterations,
                 dojio::SharedValue<Counters> counters, Bytes send_buf, Bytes recv_buf) {
  const std::int32_t seq = counters->started;
  counters->started += 1;
  counters->send_times[static_cast<std::size_t>(seq)] = std::chrono::steady_clock::now();
  std::memcpy(send_buf.data(), &seq, sizeof(seq));
  ring.submit(
      dojio::send(fd, std::move(send_buf)), [fd, payload_size, iterations, counters, recv_buf = std::move(recv_buf)](
                                                dojio::RingEngine& r, dojio::Result<SendResult> res) mutable {
        if (!res.has_value() || res->size != payload_size) {
          counters->failed += 1;
          r.request_stop();
          return;
        }
        ping_a_recv(r, fd, payload_size, iterations, std::move(counters), std::move(recv_buf), std::move(res->buffer));
      });
}

} // namespace

int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_async_udp_pingpong",
                           "Two UDP sockets on the loopback interface exchange datagrams through one RingEngine.");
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

  auto engine = dojio::result_or_fail(
      dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 1024, .sqpoll = sqpoll}), "ring engine");

  BoundAddress addr_a{};
  BoundAddress addr_b{};
  const std::int32_t a = make_udp_socket(*engine, family, ipv6, addr_a);
  const std::int32_t b = make_udp_socket(*engine, family, ipv6, addr_b);
  // connect both sockets so the Send/Recv operations can be used
  if (::connect(a, reinterpret_cast<const sockaddr*>(&addr_b.storage), addr_b.length) != 0 ||
      ::connect(b, reinterpret_cast<const sockaddr*>(&addr_a.storage), addr_a.length) != 0) {
    fmt::print(stderr, "connect: {}\n", std::error_code(errno, std::system_category()).message());
    ::close(a);
    ::close(b);
    return 1;
  }

  dojio::SharedValue<Counters> counters = dojio::SharedValue<Counters>::make();
  counters->latencies_ns.resize(static_cast<std::size_t>(iterations));
  counters->send_times.resize(static_cast<std::size_t>(iterations));

  // arm the echo side first, then prime the sender pipeline with `window` datagrams
  const std::int32_t start_chains = std::min(window, iterations);
  for (std::int32_t i = 0; i < window; ++i) {
    echo_b_recv(*engine, dojio::FileDescriptor{b}, payload_size, counters,
                Bytes(static_cast<std::size_t>(payload_size)), Bytes(static_cast<std::size_t>(payload_size)));
  }
  for (std::int32_t i = 0; i < start_chains; ++i) {
    ping_a_send(*engine, dojio::FileDescriptor{a}, payload_size, iterations, counters,
                Bytes(static_cast<std::size_t>(payload_size)), Bytes(static_cast<std::size_t>(payload_size)));
  }

  const auto t_start = std::chrono::steady_clock::now();
  engine->process(dojio::RingEngine::ProcessMode::Forever);
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_start).count();

  ::close(a);
  ::close(b);

  if (counters->failed != 0 || counters->completed != iterations) {
    fmt::print(stderr, "{} round trips completed, {} failed\n", counters->completed, counters->failed);
    return 1;
  }

  std::vector<std::int64_t>& latencies_ns = counters->latencies_ns;
  std::sort(latencies_ns.begin(), latencies_ns.end());
  const std::int64_t min = latencies_ns.front();
  const std::int64_t max = latencies_ns.back();
  const std::uint64_t lat_count = static_cast<std::uint64_t>(latencies_ns.size());
  const std::int64_t p50 = latencies_ns[static_cast<std::size_t>(lat_count / 2)];
  const std::int64_t p99 = latencies_ns[static_cast<std::size_t>((lat_count * 99) / 100)];
  const double avg = std::accumulate(latencies_ns.begin(), latencies_ns.end(), 0.0) / static_cast<double>(lat_count);

  fmt::print("dojio UDP ping-pong: {} round trips, payload {} bytes, window {} (sqpoll {})\n", counters->completed,
             payload_size, window, sqpoll ? "on" : "off");
  fmt::print("  round-trip latency (us): min {:.3f}  avg {:.3f}  p50 {:.3f}  p99 {:.3f}  max {:.3f}\n",
             static_cast<double>(min) / 1e3, avg / 1e3, static_cast<double>(p50) / 1e3, static_cast<double>(p99) / 1e3,
             static_cast<double>(max) / 1e3);
  const double wall_s = static_cast<double>(elapsed) / 1e9;
  fmt::print("  wall time: {:.3f} s, throughput: {:.0f} round trips/s ({:.2f} MiB/s payload)\n", wall_s,
             static_cast<double>(counters->completed) / wall_s,
             static_cast<double>(counters->completed) / wall_s * (2.0 * static_cast<double>(payload_size)) /
                 (1024.0 * 1024.0));
  return 0;
}
