// demo_async_tcp_hello: single-threaded TCP hello-world server with N multi-threaded
// clients, callback edition.
//
// Demonstrates: a share-nothing multi-engine design — one RingEngine per OS thread —
// with io_uring fixed buffers (RegisteredMemoryPool) for zero-allocation I/O on the
// hot path, and batched send/recv to amortize the per-operation cost.
//
// One server thread owns a dojio::RingEngine, a single listening socket on
// 127.0.0.1:<base_port> and a dojio::RegisteredMemoryPool of fixed buffers; it
// accepts all N client connections on that socket. N client threads each own a
// dojio::RingEngine, a small RegisteredMemoryPool and one connection to the server.
//
// To serve more than a million round trips per second from a single server core, the
// demo amortizes the per-operation cost over `batch` messages. The client fills a
// buffer with `batch` copies of "hello" and sends the whole buffer in one send(2); the
// server receives a whole batch (dojio::MessageFlag::wait_all), replies with a pre-filled buffer of
// `batch` copies of "world" in one send(2). Each connection runs `window` independent
// recv/send chains, so `window * batch` requests are in flight and the server performs
// one recv(2) + one send(2) per batch of messages. The demo reports the aggregate
// throughput and the server thread CPU time, i.e. the throughput per single core.
//
// Every recv/send is issued with a buffer borrowed from the pool: a RegisteredBuffer
// aliasing a chunk of the pre-registered, cache-line aligned mmap region. The buffer
// is embedded in the operation and comes back through the completion result, so no
// buffer memory is allocated on the I/O path and the layout is stable for the whole
// run. Only the counters are shared, kept in a dojio::SharedValue.
//
// usage: demo_async_tcp_hello [options]  (see --help; positional clients/messages/port are accepted)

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

using RecvResult = dojio::RecvResult<dojio::RegisteredBuffer>;
using SendResult = dojio::SendResult<dojio::RegisteredBuffer>;

/// Server-side counters shared by every connection callback.
struct ServerCounters {
  std::int32_t num_clients = 0;
  std::int32_t accepted = 0;
  std::int32_t active = 0;
};

/// One accepted connection. Its `window` chains watch it, so `closed` makes sure
/// `active` is decremented once, and `remaining_chains` closes the socket fd once the
/// last chain exits.
struct ConnectionState {
  dojio::FileDescriptor fd{};
  std::int32_t remaining_chains = 0;
  bool closed = false;

  ~ConnectionState() {
    if (fd.value() >= 0) {
      ::close(fd.value());
    }
  }
};

/// Client-side counters shared by the `window` chains of one connection.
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

/// Terminates a server connection: the buffers are dropped (returned to the pool) and
/// the server stops once every accepted client is gone.
void server_connection_done(dojio::RingEngine& ring, dojio::SharedValue<ServerCounters> counters,
                            std::int32_t num_clients) {
  counters->active -= 1;
  if (counters->accepted == num_clients && counters->active == 0) {
    ring.request_stop();
  }
}

/// Ends the connection once, whichever of the `window` chains notices the close first,
/// and closes the accepted socket once every chain for that connection has finished.
void connection_closed(dojio::RingEngine& ring, dojio::SharedValue<ServerCounters> counters,
                       dojio::SharedValue<ConnectionState> state, std::int32_t num_clients) {
  state->remaining_chains -= 1;
  if (state->remaining_chains == 0 && state->fd.value() >= 0) {
    ::close(state->fd.value());
    state->fd = dojio::FileDescriptor{};
  }
  if (!state->closed) {
    state->closed = true;
    server_connection_done(ring, std::move(counters), num_clients);
  }
}

void conn_send(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::int32_t num_clients,
               dojio::SharedValue<ServerCounters> counters, dojio::SharedValue<ConnectionState> state,
               dojio::RegisteredBuffer send_buf, dojio::RegisteredBuffer recv_buf);

/// Receives one whole batch on an accepted connection, then replies.
void conn_recv(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::int32_t num_clients,
               dojio::SharedValue<ServerCounters> counters, dojio::SharedValue<ConnectionState> state,
               dojio::RegisteredBuffer recv_buf, dojio::RegisteredBuffer send_buf) {
  ring.submit(dojio::recv(fd, std::move(recv_buf), dojio::MessageFlag::wait_all),
              [fd, num_clients, counters, state,
               send_buf = std::move(send_buf)](dojio::RingEngine& r, dojio::Result<RecvResult> res) mutable {
                if (!res.has_value() || res->size == 0) {
                  connection_closed(r, counters, state, num_clients); // client went away
                  return;
                }
                conn_send(r, fd, num_clients, std::move(counters), std::move(state), std::move(send_buf),
                          std::move(res->buffer));
              });
}

/// Replies with a whole batch on an accepted connection, then arms the next receive.
void conn_send(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::int32_t num_clients,
               dojio::SharedValue<ServerCounters> counters, dojio::SharedValue<ConnectionState> state,
               dojio::RegisteredBuffer send_buf, dojio::RegisteredBuffer recv_buf) {
  ring.submit(dojio::send(fd, std::move(send_buf)), [fd, num_clients, counters, state, recv_buf = std::move(recv_buf)](
                                                        dojio::RingEngine& r, dojio::Result<SendResult> res) mutable {
    if (!res.has_value() || res->size == 0) {
      connection_closed(r, counters, state, num_clients);
      return;
    }
    conn_recv(r, fd, num_clients, std::move(counters), std::move(state), std::move(recv_buf), std::move(res->buffer));
  });
}

/// Arms the next accept; called until every client is connected.
void accept_next(dojio::RingEngine& ring, dojio::FileDescriptor lfd, std::int32_t num_clients,
                 dojio::SharedValue<ServerCounters> counters, dojio::RegisteredMemoryPool& pool, std::int32_t window,
                 std::int32_t batch) {
  ring.submit(dojio::accept(lfd), [lfd, num_clients, counters, pool = &pool, window,
                                   batch](dojio::RingEngine& r, dojio::Result<dojio::AcceptResult> res) mutable {
    if (!res.has_value()) {
      if (counters->accepted < num_clients) {
        accept_next(r, lfd, num_clients, std::move(counters), *pool, window, batch); // keep waiting for clients
      }
      return;
    }
    counters->accepted += 1;
    counters->active += 1;
    enable_nodelay(res->fd.value());
    dojio::SharedValue<ConnectionState> state = dojio::SharedValue<ConnectionState>::make();
    state->fd = res->fd;
    state->remaining_chains = window;
    // `window` independent chains, each owning one recv buffer and one send buffer
    for (std::int32_t i = 0; i < window; ++i) {
      auto recv_buf = dojio::result_or_fail(pool->borrow(), "server: borrow");
      auto send_buf = dojio::result_or_fail(pool->borrow(), "server: borrow");
      for (std::int32_t j = 0; j < batch; ++j) {
        send_buf.append(k_reply);
      }
      conn_recv(r, res->fd, num_clients, counters, state, std::move(recv_buf), std::move(send_buf));
    }
    if (counters->accepted < num_clients) {
      accept_next(r, lfd, num_clients, std::move(counters), *pool, window, batch); // keep accepting
    }
  });
}

void client_recv(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::int32_t messages, std::int32_t batch,
                 dojio::SharedValue<ClientCounters> counters, dojio::RegisteredBuffer recv_buf,
                 dojio::RegisteredBuffer send_buf);

/// Sends one whole batch on a client connection, then arms the matching receive.
void client_send(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::int32_t messages, std::int32_t batch,
                 dojio::SharedValue<ClientCounters> counters, dojio::RegisteredBuffer send_buf,
                 dojio::RegisteredBuffer recv_buf) {
  ring.submit(dojio::send(fd, std::move(send_buf)), [fd, messages, batch, counters, recv_buf = std::move(recv_buf)](
                                                        dojio::RingEngine& r, dojio::Result<SendResult> res) mutable {
    if (!res.has_value() || res->size == 0) {
      r.request_stop();
      return;
    }
    client_recv(r, fd, messages, batch, std::move(counters), std::move(recv_buf), std::move(res->buffer));
  });
}

/// Receives one reply batch, counts the round trips and sends the next batch.
void client_recv(dojio::RingEngine& ring, dojio::FileDescriptor fd, std::int32_t messages, std::int32_t batch,
                 dojio::SharedValue<ClientCounters> counters, dojio::RegisteredBuffer recv_buf,
                 dojio::RegisteredBuffer send_buf) {
  ring.submit(dojio::recv(fd, std::move(recv_buf), dojio::MessageFlag::wait_all),
              [fd, messages, batch, counters, send_buf = std::move(send_buf)](dojio::RingEngine& r,
                                                                              dojio::Result<RecvResult> res) mutable {
                if (!res.has_value() || res->size == 0) {
                  r.request_stop();
                  return;
                }
                // the last batch may be partial: never count more than `messages`
                counters->count += std::min(batch, messages - counters->count);
                if (counters->sent < counters->total_batches) {
                  counters->sent += 1;
                  client_send(r, fd, messages, batch, std::move(counters), std::move(send_buf), std::move(res->buffer));
                } else if (counters->count >= messages) {
                  r.request_stop();
                }
              });
}

} // namespace

int main(int argc, char** argv) {
  cxxopts::Options options("demo_async_tcp_hello",
                           "Single-threaded TCP hello-world server with N multi-threaded clients.");
  // clang-format off
  options.add_options()
      ("c,clients", "Number of client threads", cxxopts::value<std::int32_t>()->default_value("4"), "N")
      ("m,messages", "Messages exchanged per connection", cxxopts::value<std::int32_t>()->default_value("200000"), "N")
      ("p,port", "Base TCP port the server listens on", cxxopts::value<std::int32_t>()->default_value("24100"), "N")
      ("w,window", "Independent recv/send chains kept in flight per connection", cxxopts::value<std::int32_t>()->default_value("4"), "N")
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
  const std::int32_t raw_port = args["port"].as<std::int32_t>();
  const std::int32_t window = args["window"].as<std::int32_t>();
  const std::int32_t batch = args["batch"].as<std::int32_t>();
  const std::uint32_t entries = args["entries"].as<std::uint32_t>();
  const bool ipv6 = args.count("ipv6") != 0;
  const bool sqpoll = args.count("sqpoll") != 0;
  if (num_clients <= 0 || messages <= 0 || window <= 0 || batch <= 0 || raw_port < 1 || raw_port > 65535 ||
      entries == 0 || entries > 32768) {
    fmt::print(
        stderr,
        "clients, messages, window and batch must be positive; port must be in [1, 65535]; entries in [1, 32768]\n");
    return 1;
  }
  const std::uint16_t base_port = static_cast<std::uint16_t>(raw_port);
  const dojio::AddressFamily family = ipv6 ? dojio::AddressFamily::Inet6 : dojio::AddressFamily::Inet;
  const std::uint64_t batch_bytes = static_cast<std::uint64_t>(batch) * k_message_size;
  const dojio::RingEngineOptions engine_opts{.entries = entries, .sqpoll = sqpoll};

  std::atomic<std::int32_t> ready{0};
  std::atomic<double> server_cpu{0.0};
  std::vector<std::thread> clients;
  std::vector<std::int64_t> client_msgs(static_cast<std::size_t>(num_clients), 0);
  std::vector<double> client_seconds(static_cast<std::size_t>(num_clients), 0.0);

  // single server thread: one RingEngine + one listening socket, accepts all N clients
  std::thread server([&] {
    auto engine = dojio::result_or_fail(dojio::RingEngine::create(engine_opts), "server: ring engine");
    // one pool for the whole server: `window` chains per connection, each owning one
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
    // bind through the RingEngine (IORING_OP_BIND on a recent kernel, inline bind(2) otherwise)
    dojio::BindOp bind_op = ipv6 ? dojio::bind(dojio::FileDescriptor{lfd}, dojio::Ipv6Endpoint::loopback(base_port))
                                 : dojio::bind(dojio::FileDescriptor{lfd}, dojio::Ipv4Endpoint::loopback(base_port));
    engine->submit(std::move(bind_op), [](dojio::RingEngine&, dojio::Result<dojio::BindResult> r) {
      dojio::result_or_fail(std::move(r), "server: bind");
    });
    engine->process(dojio::RingEngine::ProcessMode::Batch);
    // listen through the RingEngine (IORING_OP_LISTEN on a recent kernel, inline listen(2) otherwise)
    engine->submit(dojio::listen(dojio::FileDescriptor{lfd}, 128),
                   [](dojio::RingEngine&, dojio::Result<dojio::ListenResult> r) {
                     dojio::result_or_fail(std::move(r), "server: listen");
                   });
    engine->process(dojio::RingEngine::ProcessMode::Batch);
    ready.fetch_add(1);

    dojio::SharedValue<ServerCounters> counters = dojio::SharedValue<ServerCounters>::make();
    counters->num_clients = num_clients;
    const double cpu_start = thread_cpu_seconds();
    accept_next(*engine, dojio::FileDescriptor{lfd}, num_clients, counters, pool, window, batch);
    engine->process(dojio::RingEngine::ProcessMode::Forever);
    server_cpu.store(thread_cpu_seconds() - cpu_start);
    // Destroy engine before pool so any still-pending actions return their RegisteredBuffers first.
    engine.reset();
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
      // `window` chains, each owning one send buffer and one recv buffer
      dojio::RegisteredMemoryPool pool = dojio::result_or_fail(
          dojio::RegisteredMemoryPool::create(engine->ring(), batch_bytes,
                                              static_cast<std::uint64_t>(2) * static_cast<std::uint64_t>(window)),
          fmt::format("client {}", i));
      const std::int32_t fd =
          dojio::result_or_fail(dojio::create_socket(family, dojio::SocketType::Stream, dojio::SocketProtocol::Tcp),
                                fmt::format("client {}: socket", i))
              .value();
      enable_nodelay(fd);
      // connect through the engine with the Connect operation (the server is listening:
      // the ready counter was incremented after its listen completed)
      dojio::ConnectOp connect_op =
          ipv6 ? dojio::connect(dojio::FileDescriptor{fd}, dojio::Ipv6Endpoint::loopback(base_port))
               : dojio::connect(dojio::FileDescriptor{fd}, dojio::Ipv4Endpoint::loopback(base_port));
      engine->submit(std::move(connect_op), [](dojio::RingEngine&, dojio::Result<dojio::ConnectResult> r) {
        dojio::result_or_fail(std::move(r), "client: connect");
      });
      engine->process(dojio::RingEngine::ProcessMode::Batch);

      dojio::SharedValue<ClientCounters> counters = dojio::SharedValue<ClientCounters>::make();
      counters->total_batches = (messages / batch) + ((messages % batch) != 0 ? 1 : 0);
      const std::int32_t start_chains = std::min(window, counters->total_batches);

      const auto start = std::chrono::steady_clock::now();
      for (std::int32_t c = 0; c < start_chains; ++c) {
        auto send_buf = dojio::result_or_fail(pool.borrow(), fmt::format("client {}: borrow", i));
        auto recv_buf = dojio::result_or_fail(pool.borrow(), fmt::format("client {}: borrow", i));
        for (std::int32_t j = 0; j < batch; ++j) {
          send_buf.append(k_request);
        }
        counters->sent += 1;
        client_send(*engine, dojio::FileDescriptor{fd}, messages, batch, counters, std::move(send_buf),
                    std::move(recv_buf));
      }
      engine->process(dojio::RingEngine::ProcessMode::Forever);
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start);
      client_msgs[static_cast<std::size_t>(i)] = counters->count;
      client_seconds[static_cast<std::size_t>(i)] = static_cast<double>(elapsed.count()) / 1e9;
      // Destroy engine before pool so any still-pending actions return their RegisteredBuffers first.
      engine.reset();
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
  fmt::print("dojio TCP hello-world: 1 server thread + {} client threads x {} messages\n", num_clients, messages);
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
