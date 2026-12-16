// Single-threaded TCP hello-world server with N multi-threaded clients, effio edition.
//
// One server thread owns a dojio::RingEngine, a single listening socket on
// 127.0.0.1:<base_port> and a dojio::RegisteredMemoryPool of fixed buffers; inside
// one dojio::effio::FiberScheduler it accepts all N client connections and runs
// `window` echo worker fibers per connection, each a plain `recv -> send` while loop.
// N client threads each own a dojio::RingEngine, a small RegisteredMemoryPool, one
// connection to the server and `window` ping worker fibers running `send -> recv`.
//
// To serve more than a million round trips per second from a single server core, the
// demo amortizes the per-operation cost over `batch` messages. The client fills a
// buffer with `batch` copies of "hello" and sends the whole buffer in one send(2); the
// server receives a whole batch (MessageFlag::wait_all), replies with a pre-filled buffer of
// `batch` copies of "world" in one send(2). Each connection runs `window` independent
// worker fibers, so `window * batch` requests are in flight and the server performs
// one recv(2) + one send(2) per batch of messages. The demo reports the aggregate
// throughput and the server thread CPU time, i.e. the throughput per single core.
//
// Every recv/send is issued with a buffer borrowed from the pool: a RegisteredBuffer
// aliasing a chunk of the pre-registered, cache-line aligned mmap region. The buffer
// is embedded in the operation and comes back through the completion result, so no
// buffer memory is allocated on the I/O path and the layout is stable for the whole
// run.
//
// usage: demo_effio_tcp_hello [options]  (see --help; positional clients/messages/port are accepted)

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio> // for stderr
#include <cxxopts.hpp>
#include <fmt/format.h>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <dojio/dojio.hpp>

namespace {

/// Message sent by a client for every round trip.
constexpr std::string_view k_request = "hello";
/// Message sent back by the server for every round trip.
constexpr std::string_view k_reply = "world";
static_assert(k_request.size() == k_reply.size());
/// Size of one message.
constexpr std::uint64_t k_message_size = k_request.size();

/// Client-side counters shared by the `window` worker fibers of one connection
/// (single scheduler thread, so plain integers suffice).
struct ClientCounters {
  /// Round trips received so far.
  std::int32_t count = 0;
  /// Batches handed to the engine so far.
  std::int32_t sent = 0;
  /// Total number of batches to send.
  std::int32_t total_batches = 0;
};

/// CPU time of the calling thread, in seconds.
double thread_cpu_seconds() {
  struct timespec ts {};
  ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

/// Disables Nagle: the demo exchanges small messages and wants every send on the wire.
void enable_nodelay(std::int32_t fd) {
  const std::int32_t one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

} // namespace

int main(int argc, char** argv) {
  cxxopts::Options options("demo_effio_tcp_hello",
                           "Single-threaded effio TCP hello-world server with N multi-threaded fiber clients.");
  // clang-format off
  options.add_options()
      ("c,clients", "Number of client threads", cxxopts::value<std::int32_t>()->default_value("4"), "N")
      ("m,messages", "Messages exchanged per connection", cxxopts::value<std::int32_t>()->default_value("200000"), "N")
      ("p,port", "Base TCP port the server listens on", cxxopts::value<std::int32_t>()->default_value("24100"), "N")
      ("w,window", "Independent recv/send worker fibers kept in flight per connection", cxxopts::value<std::int32_t>()->default_value("4"), "N")
      ("b,batch", "Messages coalesced in a single send(2)/recv(2)", cxxopts::value<std::int32_t>()->default_value("32"), "N")
      ("e,entries", "Number of io_uring submission/completion entries", cxxopts::value<std::uint32_t>()->default_value("1024"), "N")
      ("6,ipv6", "Use the IPv6 loopback address (::1) instead of 127.0.0.1")
      ("s,sqpoll", "Enable io_uring SQ polling (requires privileges)")
      ("h,help", "Print this help and exit");
  // clang-format on
  // the historical positional form (clients messages port) keeps working, and the
  // options stay visible in --help
  options.parse_positional({"clients", "messages", "port"});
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

  const std::int32_t num_clients = args["clients"].as<std::int32_t>();
  const std::int32_t messages = args["messages"].as<std::int32_t>();
  const std::uint16_t base_port = static_cast<std::uint16_t>(args["port"].as<std::int32_t>());
  const std::int32_t window = args["window"].as<std::int32_t>();
  const std::int32_t batch = args["batch"].as<std::int32_t>();
  const std::uint32_t entries = args["entries"].as<std::uint32_t>();
  const bool ipv6 = args.count("ipv6") != 0;
  const bool sqpoll = args.count("sqpoll") != 0;
  if (num_clients <= 0 || messages <= 0 || window <= 0 || batch <= 0) {
    fmt::print(stderr, "clients, messages, window and batch must be positive\n");
    return 1;
  }
  const dojio::AddressFamily family = ipv6 ? dojio::AddressFamily::Inet6 : dojio::AddressFamily::Inet;
  const std::uint64_t batch_bytes = static_cast<std::uint64_t>(batch) * k_message_size;
  const dojio::RingEngineOptions engine_opts{.entries = entries, .sqpoll = sqpoll};
  const dojio::effio::SchedulerOptions sched_opts{.ring = {.entries = entries, .sqpoll = sqpoll}};
  const auto bind_ep = [&](dojio::FileDescriptor fd) {
    return ipv6 ? dojio::effio::bind(fd, dojio::Ipv6Endpoint::loopback(base_port))
                : dojio::effio::bind(fd, dojio::Ipv4Endpoint::loopback(base_port));
  };
  const auto connect_ep = [&](dojio::FileDescriptor fd) {
    return ipv6 ? dojio::effio::connect(fd, dojio::Ipv6Endpoint::loopback(base_port))
                : dojio::effio::connect(fd, dojio::Ipv4Endpoint::loopback(base_port));
  };

  std::atomic<std::int32_t> ready{0};
  std::atomic<double> server_cpu{0.0};
  std::vector<std::thread> clients;
  std::vector<std::int64_t> client_msgs(static_cast<std::size_t>(num_clients), 0);
  std::vector<double> client_seconds(static_cast<std::size_t>(num_clients), 0.0);

  // single server thread: one RingEngine + one listening socket, accepts all N clients
  // and echoes batches from `window` worker fibers per connection
  std::thread server([&] {
    auto engine = dojio::result_or_fail(dojio::RingEngine::create(engine_opts), "server: ring engine");
    // one pool for the whole server: `window` workers per connection, each owning one
    // recv buffer and one send buffer of one batch
    dojio::RegisteredMemoryPool pool = dojio::result_or_fail(
        dojio::RegisteredMemoryPool::create(engine->ring(), batch_bytes,
                                            static_cast<std::uint64_t>(2) * static_cast<std::uint64_t>(window) *
                                                static_cast<std::uint64_t>(num_clients)),
        "server: memory pool");
    const std::int32_t lfd =
        dojio::result_or_fail(dojio::create_socket(family, dojio::SocketType::Stream, dojio::SocketProtocol::Tcp,
                                                   dojio::SocketFlag::cloexec),
                              "server: socket")
            .value();
    const std::int32_t one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    dojio::effio::run(
        *engine,
        [&] {
          dojio::result_or_fail(bind_ep(dojio::FileDescriptor{lfd}), "server: bind");
          dojio::result_or_fail(dojio::effio::listen(dojio::FileDescriptor{lfd}, 128), "server: listen");
          ready.fetch_add(1);

          const double cpu_start = thread_cpu_seconds();
          dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
            std::int32_t accepted = 0;
            while (accepted < num_clients) {
              auto acc = dojio::effio::accept(dojio::FileDescriptor{lfd});
              if (!acc.has_value()) {
                continue; // keep waiting for clients
              }
              accepted += 1;
              enable_nodelay(acc->fd.value());
              // `window` independent worker fibers, each owning one recv buffer and one
              // pre-filled send buffer
              for (std::int32_t w = 0; w < window; ++w) {
                auto recv_buf = dojio::result_or_fail(pool.borrow(), "server: borrow");
                auto send_buf = dojio::result_or_fail(pool.borrow(), "server: borrow");
                for (std::int32_t j = 0; j < batch; ++j) {
                  send_buf.append(k_reply);
                }
                sw.fork(
                    [&, conn_fd = acc->fd, recv_buf = std::move(recv_buf), send_buf = std::move(send_buf)]() mutable {
                      while (true) {
                        auto recvd = dojio::effio::recv(conn_fd, std::move(recv_buf), dojio::MessageFlag::wait_all);
                        if (!recvd.has_value() || recvd->size == 0) {
                          return; // client went away
                        }
                        recv_buf = std::move(recvd->buffer);
                        auto sent = dojio::effio::send(conn_fd, std::move(send_buf));
                        if (!sent.has_value() || sent->size == 0) {
                          return;
                        }
                        send_buf = std::move(sent->buffer);
                      }
                    });
              }
            }
          });
          server_cpu.store(thread_cpu_seconds() - cpu_start);
        },
        sched_opts);
    ::close(lfd);
  });

  // N client threads: one RingEngine + one connection each, all to the same server port
  for (std::int32_t i = 0; i < num_clients; ++i) {
    clients.emplace_back([&, i] {
      while (ready.load() < 1) {
        std::this_thread::yield();
      }
      auto engine =
          dojio::result_or_fail(dojio::RingEngine::create(engine_opts), fmt::format("client {}: ring engine", i));
      // `window` workers, each owning one send buffer and one recv buffer
      dojio::RegisteredMemoryPool pool = dojio::result_or_fail(
          dojio::RegisteredMemoryPool::create(engine->ring(), batch_bytes,
                                              static_cast<std::uint64_t>(2) * static_cast<std::uint64_t>(window)),
          fmt::format("client {}", i));
      const std::int32_t fd =
          dojio::result_or_fail(dojio::create_socket(family, dojio::SocketType::Stream, dojio::SocketProtocol::Tcp),
                                fmt::format("client {}: socket", i))
              .value();
      enable_nodelay(fd);

      ClientCounters counters;
      counters.total_batches = (messages + batch - 1) / batch;

      const auto start = std::chrono::steady_clock::now();
      dojio::effio::run(
          *engine,
          [&] {
            dojio::result_or_fail(connect_ep(dojio::FileDescriptor{fd}), "client: connect");
            dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
              const std::int32_t start_chains = std::min(window, counters.total_batches);
              for (std::int32_t c = 0; c < start_chains; ++c) {
                auto send_buf = dojio::result_or_fail(pool.borrow(), fmt::format("client {}: borrow", i));
                auto recv_buf = dojio::result_or_fail(pool.borrow(), fmt::format("client {}: borrow", i));
                for (std::int32_t j = 0; j < batch; ++j) {
                  send_buf.append(k_request);
                }
                sw.fork([&, conn_fd = dojio::FileDescriptor{fd}, send_buf = std::move(send_buf),
                         recv_buf = std::move(recv_buf)]() mutable {
                  while (counters.sent < counters.total_batches && counters.count < messages) {
                    counters.sent += 1;
                    auto sent = dojio::effio::send(conn_fd, std::move(send_buf));
                    if (!sent.has_value() || sent->size == 0) {
                      return;
                    }
                    send_buf = std::move(sent->buffer);
                    auto recvd = dojio::effio::recv(conn_fd, std::move(recv_buf), dojio::MessageFlag::wait_all);
                    if (!recvd.has_value() || recvd->size == 0) {
                      return;
                    }
                    recv_buf = std::move(recvd->buffer);
                    // the last batch may be partial: never count more than `messages`
                    counters.count += std::min(batch, messages - counters.count);
                  }
                });
              }
            });
          },
          sched_opts);
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start);
      client_msgs[static_cast<std::size_t>(i)] = counters.count;
      client_seconds[static_cast<std::size_t>(i)] = static_cast<double>(elapsed.count()) / 1e9;
      ::close(fd);
    });
  }

  for (auto& t : clients) {
    t.join();
  }
  server.join();

  std::int64_t total_msgs = 0;
  double wall = 0.0;
  for (std::int32_t i = 0; i < num_clients; ++i) {
    total_msgs += client_msgs[static_cast<std::size_t>(i)];
    if (client_seconds[static_cast<std::size_t>(i)] > wall) {
      wall = client_seconds[static_cast<std::size_t>(i)];
    }
    fmt::print("  client {}: {} round trips in {:.3f} s ({:.0f} rt/s, avg latency {:.2f} us)\n", i,
               client_msgs[static_cast<std::size_t>(i)], client_seconds[static_cast<std::size_t>(i)],
               static_cast<double>(client_msgs[static_cast<std::size_t>(i)]) /
                   client_seconds[static_cast<std::size_t>(i)],
               client_seconds[static_cast<std::size_t>(i)] * 1e6 /
                   static_cast<double>(client_msgs[static_cast<std::size_t>(i)]));
  }
  const double cpu = server_cpu.load();
  const double rt_per_s = wall > 0.0 ? static_cast<double>(total_msgs) / wall : 0.0;
  const double bytes_per_rt = static_cast<double>(k_request.size() + k_reply.size());
  fmt::print("dojio effio TCP hello-world: 1 server thread + {} client threads x {} messages\n", num_clients, messages);
  fmt::print("  sqpoll {} entries {} window {} batch {} ({} B buffers)\n", sqpoll ? "on" : "off", entries, window,
             batch, batch_bytes);
  fmt::print("  total round trips: {} in {:.3f} s\n", total_msgs, wall);
  fmt::print("  throughput: {:.0f} round trips/s ({:.2f} MiB/s payload)\n", rt_per_s,
             rt_per_s * bytes_per_rt / (1024.0 * 1024.0));
  fmt::print("  avg round-trip latency: {:.2f} us\n", wall * 1e6 / static_cast<double>(total_msgs));
  fmt::print("  server thread CPU: {:.3f} s ({:.2f} core busy during the run)\n", cpu, wall > 0.0 ? cpu / wall : 0.0);
  fmt::print("  server throughput per server-CPU second: {:.0f} round trips/s\n",
             cpu > 0.0 ? static_cast<double>(total_msgs) / cpu : 0.0);
  return 0;
}
