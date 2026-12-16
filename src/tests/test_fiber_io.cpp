#include <doctest/doctest.h>

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <dojio/fiber.hpp>
#include <dojio/memory_pool.hpp>

#include "c_compat_helper.h"

namespace {

std::string make_tmp_path(const std::string& tag) {
  static std::int32_t counter = 0;
  counter += 1;
  return (std::filesystem::temp_directory_path() / fmt::format("dojio_fiber_test_{}_{}_{}", tag, ::getpid(), counter))
      .string();
}

std::vector<std::byte> to_bytes(std::string_view s) {
  return {reinterpret_cast<const std::byte*>(s.data()), reinterpret_cast<const std::byte*>(s.data()) + s.size()};
}

std::string to_string(const std::vector<std::byte>& b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }

/// Runs fn inside effio::run with a fresh RingEngine and returns fn's value.
template <typename Fn> auto run_fiber(Fn&& fn) {
  return dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 256}}, std::forward<Fn>(fn));
}

} // namespace

TEST_CASE("fiber file I/O: open, open_at, pwrite, fsync, pread, fstat, ftruncate, close, mkdir, unlink") {
  const std::string path = make_tmp_path("file_io");
  run_fiber([&] {
    auto opened = dojio::effio::open(
        path, dojio::OpenFlag::read | dojio::OpenFlag::write | dojio::OpenFlag::create | dojio::OpenFlag::truncate,
        dojio::k_default_file_mode);
    REQUIRE(opened.has_value());
    const dojio::FileDescriptor fd = opened->fd;

    auto written = dojio::effio::pwrite(fd, 0, to_bytes("hello fiber world"));
    REQUIRE(written.has_value());
    CHECK(written->size == 17);

    auto synced = dojio::effio::fsync(fd);
    CHECK(synced.has_value());

    auto stat = dojio::effio::fstat(fd);
    REQUIRE(stat.has_value());
    CHECK(stat->size == 17);

    auto truncated = dojio::effio::ftruncate(fd, 10);
    CHECK(truncated.has_value());
    auto stat2 = dojio::effio::fstat(fd);
    REQUIRE(stat2.has_value());
    CHECK(stat2->size == 10);

    auto read_back = dojio::effio::pread(fd, 0, std::vector<std::byte>(10));
    REQUIRE(read_back.has_value());
    CHECK(read_back->size == 10);
    CHECK(to_string(read_back->buffer) == "hello fibe");

    auto closed = dojio::effio::close(fd);
    CHECK(closed.has_value());

    // mkdir / unlink on a temp directory entry
    const std::string dir = make_tmp_path("mkdir");
    auto made = dojio::effio::mkdir(dir);
    CHECK(made.has_value());
    CHECK(std::filesystem::is_directory(dir));
    const std::string file_in_dir = dir + "/entry.txt";
    auto opened2 = dojio::effio::open(file_in_dir, dojio::OpenFlag::write | dojio::OpenFlag::create);
    REQUIRE(opened2.has_value());
    static_cast<void>(dojio::effio::close(opened2->fd));
    auto unlinked = dojio::effio::unlink(file_in_dir);
    CHECK(unlinked.has_value());
    auto rmdir = dojio::effio::rmdir(dir);
    CHECK(rmdir.has_value());
    CHECK_FALSE(std::filesystem::exists(dir));

    static_cast<void>(dojio::effio::unlink(path));
  });
}

TEST_CASE("fiber pipe round-trip across two fibers") {
  run_fiber([&] {
    // the fds live in the root body frame (alive while the children run); capturing
    // locals of the Switch::run callback by reference would dangle once it returns
    auto piped = dojio::effio::pipe();
    REQUIRE(piped.has_value());
    const dojio::FileDescriptor read_fd = piped->fds[0];
    const dojio::FileDescriptor write_fd = piped->fds[1];
    std::string received;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&] {
        auto r = dojio::effio::read(read_fd, std::vector<std::byte>(64));
        REQUIRE(r.has_value());
        received = to_string(r->buffer);
      });
      sw.fork([&] {
        auto s = dojio::effio::write(write_fd, to_bytes("pong"));
        REQUIRE(s.has_value());
        CHECK(s->size == 4);
      });
      // both children are awaited by Switch::run
      CHECK(received == "");
    });
    static_cast<void>(dojio::effio::close(read_fd));
    static_cast<void>(dojio::effio::close(write_fd));
    // after Switch::run returns, the reader fiber has completed
    CHECK(received == "pong");
  });
}

TEST_CASE("fiber TCP loopback echo with std::vector and RegisteredBuffer") {
  run_fiber([&] {
    auto engine = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
    REQUIRE(engine.has_value());
    auto pool = dojio::RegisteredMemoryPool::create((*engine)->ring(), 4096, 8);
    REQUIRE(pool.has_value());

    // shared state lives in the root body frame, which stays alive while the root
    // fiber is parked in Switch::wait_children (locals of the Switch::run callback
    // would dangle once it returns)
    auto sock = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Stream, dojio::SocketProtocol::Tcp,
                                     dojio::SocketFlag::non_block | dojio::SocketFlag::cloexec);
    REQUIRE(sock.has_value());
    const dojio::FileDescriptor lfd = *sock;
    auto bound = dojio::effio::bind(lfd, dojio::Ipv4Endpoint::loopback(0));
    REQUIRE(bound.has_value());
    auto listened = dojio::effio::listen(lfd, 16);
    REQUIRE(listened.has_value());

    // discover the bound port via fstat-free getsockname through the C API
    struct sockaddr_in sa {};
    socklen_t len = sizeof(sa);
    REQUIRE(::getsockname(lfd.value(), reinterpret_cast<struct sockaddr*>(&sa), &len) == 0);
    const std::uint16_t port = __builtin_bswap16(sa.sin_port);

    std::string echoed;
    std::uint64_t client_sent = 0;

    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      // server: accept one connection and echo one message (vector buffer)
      sw.fork([&] {
        auto accepted = dojio::effio::accept(lfd);
        REQUIRE(accepted.has_value());
        const dojio::FileDescriptor conn = accepted->fd;
        auto r = dojio::effio::recv(conn, std::vector<std::byte>(64));
        REQUIRE(r.has_value());
        echoed = to_string(r->buffer);
        auto s = dojio::effio::send(conn, std::move(r->buffer));
        REQUIRE(s.has_value());
        static_cast<void>(dojio::effio::close(conn));
      });

      // client: connect and ping-pong one message (RegisteredBuffer)
      sw.fork([&] {
        auto csock =
            dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Stream, dojio::SocketProtocol::Tcp,
                                 dojio::SocketFlag::non_block | dojio::SocketFlag::cloexec);
        REQUIRE(csock.has_value());
        auto connected = dojio::effio::connect(*csock, dojio::Ipv4Endpoint::loopback(port));
        REQUIRE(connected.has_value());
        auto buf = pool->borrow();
        REQUIRE(buf.has_value());
        buf->append("ping");
        auto s = dojio::effio::send(*csock, std::move(*buf));
        REQUIRE(s.has_value());
        client_sent = s->size;
        auto buf2 = pool->borrow();
        REQUIRE(buf2.has_value());
        auto r = dojio::effio::recv(*csock, std::move(*buf2));
        REQUIRE(r.has_value());
        CHECK(r->size == 4);
        static_cast<void>(dojio::effio::close(*csock));
      });

      CHECK(echoed == "");
    });
    static_cast<void>(dojio::effio::close(lfd));
    CHECK(echoed == "ping");
    CHECK(client_sent == 4);
  });
}

TEST_CASE("fiber UDP loopback send_to/recv_from") {
  run_fiber([&] {
    // hoisted to the root body frame so the forked children's captures stay valid
    auto rx = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Dgram, dojio::SocketProtocol::Udp,
                                   dojio::SocketFlag::non_block | dojio::SocketFlag::cloexec);
    auto tx = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Dgram, dojio::SocketProtocol::Udp,
                                   dojio::SocketFlag::non_block | dojio::SocketFlag::cloexec);
    REQUIRE(rx.has_value());
    REQUIRE(tx.has_value());
    REQUIRE(dojio::effio::bind(*rx, dojio::Ipv4Endpoint::loopback(0)).has_value());
    struct sockaddr_in sa {};
    socklen_t len = sizeof(sa);
    REQUIRE(::getsockname(rx->value(), reinterpret_cast<struct sockaddr*>(&sa), &len) == 0);
    const auto peer = dojio::Ipv4Endpoint{0x7F000001u, __builtin_bswap16(sa.sin_port)};

    std::string got;
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&] {
        auto r = dojio::effio::recv_from(*rx, std::vector<std::byte>(64));
        REQUIRE(r.has_value());
        got = to_string(r->buffer);
        CHECK(std::holds_alternative<dojio::Ipv4Endpoint>(r->peer));
      });
      sw.fork([&] {
        auto s = dojio::effio::send_to(*tx, to_bytes("udp-ping"), peer);
        REQUIRE(s.has_value());
        CHECK(s->size == 8);
      });
      CHECK(got == "");
    });
    static_cast<void>(dojio::effio::close(*rx));
    static_cast<void>(dojio::effio::close(*tx));
    CHECK(got == "udp-ping");
  });
}

TEST_CASE("effio::sleep verifies elapsed time and concurrent progress of other fibers") {
  run_fiber([&] {
    const auto start = std::chrono::steady_clock::now();
    std::int32_t finished = 0; // root body frame: alive while the children run
    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&] {
        auto r = dojio::effio::sleep(std::chrono::milliseconds(50));
        CHECK(r.has_value());
        finished += 1;
      });
      sw.fork([&] {
        // three short sleeps complete while the 50 ms one is still pending
        for (std::int32_t i = 0; i < 3; ++i) {
          static_cast<void>(dojio::effio::sleep(std::chrono::milliseconds(5)));
          finished += 1;
        }
      });
      CHECK(finished == 0);
    });
    const auto elapsed = std::chrono::steady_clock::now() - start;
    // the switch ran ~50 ms (not 50 + 15 ms serially): the fibers progressed concurrently
    CHECK(elapsed >= std::chrono::milliseconds(45));
    CHECK(elapsed < std::chrono::milliseconds(200));
  });
}

TEST_CASE("fiber directory listing: open_dir + DirStream matches std::filesystem") {
  const std::string root = make_tmp_path("dirstream");
  REQUIRE(std::filesystem::create_directories(root + "/sub"));
  {
    const std::int32_t fd = ::open((root + "/a.txt").c_str(), O_CREAT | O_WRONLY, 0644);
    REQUIRE(fd >= 0);
    ::close(fd);
    const std::int32_t fd2 = ::open((root + "/sub/b.txt").c_str(), O_CREAT | O_WRONLY, 0644);
    REQUIRE(fd2 >= 0);
    ::close(fd2);
  }
  run_fiber([&] {
    auto opened = dojio::effio::open_dir(root);
    REQUIRE(opened.has_value());
    dojio::effio::DirStream stream{std::move(*opened)};
    std::vector<std::string> names;
    for (;;) {
      auto entry = stream.next();
      REQUIRE(entry.has_value());
      if (!entry->has_value()) {
        break;
      }
      const dojio::DirEntry& dir_entry = entry->value();
      names.emplace_back(dir_entry.name.data(), dir_entry.name.size());
    }
    std::sort(names.begin(), names.end());
    CHECK(names == std::vector<std::string>({"a.txt", "sub"}));
  });
  std::filesystem::remove_all(root);
}

TEST_CASE("fiber directory listing: opendir_generator matches std::filesystem") {
  const std::string root = make_tmp_path("opendir_generator");
  REQUIRE(std::filesystem::create_directories(root + "/sub"));
  {
    const std::int32_t fd = ::open((root + "/a.txt").c_str(), O_CREAT | O_WRONLY, 0644);
    REQUIRE(fd >= 0);
    ::close(fd);
    const std::int32_t fd2 = ::open((root + "/sub/b.txt").c_str(), O_CREAT | O_WRONLY, 0644);
    REQUIRE(fd2 >= 0);
    ::close(fd2);
  }
  run_fiber([&] {
    auto opened = dojio::effio::opendir_generator(root);
    REQUIRE(opened.has_value());
    std::vector<std::string> names;
    for (const dojio::effio::DirEntryItem& item : *opened) {
      REQUIRE(item.entry.has_value());
      names.emplace_back(item.entry->name.data(), item.entry->name.size());
    }
    std::sort(names.begin(), names.end());
    CHECK(names == std::vector<std::string>({"a.txt", "sub"}));

    auto missing = dojio::effio::opendir_generator(root + "/does-not-exist");
    CHECK_FALSE(missing.has_value());

    auto early = dojio::effio::opendir_generator(root);
    REQUIRE(early.has_value());
    std::int32_t count = 0;
    for (const dojio::effio::DirEntryItem& item : *early) {
      REQUIRE(item.entry.has_value());
      count += 1;
      break;
    }
    CHECK(count == 1);
  });
  std::filesystem::remove_all(root);
}

TEST_CASE("nested custom effect handler inside effio::run composes with fiber I/O") {
  struct LogEffect {
    std::string message;
    using result_type = void;
  };
  const std::string path = make_tmp_path("nested_effect");
  {
    const std::int32_t fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(::write(fd, "effect+io", 9) == 9);
    ::close(fd);
  }
  run_fiber([&] {
    std::vector<std::string> log;
    auto opened = dojio::effio::open(path, dojio::OpenFlag::read);
    REQUIRE(opened.has_value());
    // wrap part of the fiber in a custom deep handler: LogEffect is handled
    // locally, while effio::pread delegates to the scheduler's SubmitIoEffect handler
    dojio::effio::deep::try_with(
        [&] {
          dojio::effio::perform(LogEffect{"before read"});
          auto r = dojio::effio::pread(opened->fd, 0, std::vector<std::byte>(9));
          REQUIRE(r.has_value());
          CHECK(to_string(r->buffer) == "effect+io");
          dojio::effio::perform(LogEffect{"after read"});
        },
        dojio::effio::handlers(dojio::effio::on<LogEffect>([&](LogEffect e, auto& k) {
          log.push_back(e.message);
          std::move(k).resume();
        })));
    CHECK(log == std::vector<std::string>({"before read", "after read"}));
    static_cast<void>(dojio::effio::close(opened->fd));
    static_cast<void>(dojio::effio::unlink(path));
  });
}

namespace {

struct PipeReadCtx {
  dojio::FileDescriptor fd{};
  std::vector<std::string> chunks;
};

extern "C" int pipe_read_cb(void* vctx, int step) {
  auto* ctx = static_cast<PipeReadCtx*>(vctx);
  // real fiber I/O performed from inside a C library callback frame
  return dojio::effio::c_callback_boundary(
      [&]() -> int {
        auto r = dojio::effio::read(ctx->fd, std::vector<std::byte>(16));
        if (!r.has_value()) {
          return -1;
        }
        ctx->chunks.push_back(to_string(r->buffer));
        return static_cast<int>(r->size);
      },
      -1);
}

} // namespace

TEST_CASE("C library callback performing real fiber I/O suspends and resumes inside the C frame") {
  run_fiber([&] {
    // hoisted to the root body frame so the forked children's captures stay valid
    auto piped = dojio::effio::pipe();
    REQUIRE(piped.has_value());
    PipeReadCtx ctx{.fd = piped->fds[0]};

    dojio::effio::Switch::run([&](dojio::effio::Switch& sw) {
      sw.fork([&] {
        for (std::int32_t i = 0; i < 4; ++i) {
          const std::string chunk = fmt::format("chunk{}", i);
          auto s = dojio::effio::write(piped->fds[1], to_bytes(chunk));
          REQUIRE(s.has_value());
        }
      });
      sw.fork([&] {
        // the C helper calls pipe_read_cb 4 times; each call suspends the fiber
        // inside the C frame until the writer fiber delivers the chunk
        const int total = dojio_c_test_with_callback(4, &pipe_read_cb, &ctx);
        CHECK(total == 6 + 6 + 6 + 6);
      });
      CHECK(ctx.chunks.empty());
    });
    static_cast<void>(dojio::effio::close(piped->fds[0]));
    static_cast<void>(dojio::effio::close(piped->fds[1]));
    CHECK(ctx.chunks == std::vector<std::string>({"chunk0", "chunk1", "chunk2", "chunk3"}));
  });
}

TEST_CASE("effio::create_registered_memory_pool creates a pool bound to the scheduler ring") {
  // Calling outside effio::run violates the precondition.
  CHECK_THROWS_AS(static_cast<void>(dojio::effio::create_registered_memory_pool(64U, 2U)), std::logic_error);

  const std::string path = (std::filesystem::temp_directory_path() / "dojio_effio_regpool_test").string();
  run_fiber([&] {
    auto pool_res = dojio::effio::create_registered_memory_pool(128U, 4U);
    REQUIRE(pool_res.has_value());
    dojio::RegisteredMemoryPool& pool = *pool_res;

    auto opened = dojio::effio::open(
        path, dojio::OpenFlag::create | dojio::OpenFlag::read | dojio::OpenFlag::write | dojio::OpenFlag::truncate,
        dojio::k_default_file_mode);
    REQUIRE(opened.has_value());
    const dojio::FileDescriptor fd = opened->fd;

    auto wbuf = pool.borrow();
    REQUIRE(wbuf.has_value());
    wbuf->append("effio-fixed-buf");
    auto written = dojio::effio::pwrite(fd, 0U, std::move(*wbuf));
    REQUIRE(written.has_value());
    CHECK(written->size == 15U);

    auto rbuf = pool.borrow();
    REQUIRE(rbuf.has_value());
    auto read_res = dojio::effio::pread(fd, 0U, std::move(*rbuf));
    REQUIRE(read_res.has_value());
    CHECK(read_res->size == 15U);
    CHECK(std::string_view{reinterpret_cast<const char*>(read_res->buffer.data()),
                           static_cast<std::size_t>(read_res->size)} == "effio-fixed-buf");

    CHECK(dojio::effio::close(fd).has_value());
  });
  ::unlink(path.c_str());
}
