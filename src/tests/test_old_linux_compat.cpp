// Built as its own target with -DDOJIO_FORCE_LINUX_OLD_KERNEL, which makes the
// dispatcher send the syscall-backed operations (bind/listen, ftruncate, pipe,
// mkdirat, unlinkat) down the inline path even when the running kernel exposes
// IORING_OP_BIND/LISTEN/FTRUNCATE/PIPE/MKDIRAT/UNLINKAT.
//
// The opposite path (io_uring opcodes) is covered by the regular test targets, which
// are built without the flag.

#include <doctest/doctest.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include <dojio/composite_operations.hpp>
#include <dojio/result.hpp>
#include <dojio/ring_engine.hpp>

namespace {

/// The whole point of this target: fail to build if the flag is not enforced.
#if !defined(DOJIO_FORCE_LINUX_OLD_KERNEL)
#error "this target requires -DDOJIO_FORCE_LINUX_OLD_KERNEL"
#endif

std::string make_tmp_path(const std::string& tag) {
  static std::int32_t counter = 0;
  counter += 1;
  return (std::filesystem::temp_directory_path() / fmt::format("dojio_test_{}_{}_{}", tag, ::getpid(), counter))
      .string();
}

std::string make_tmp_file(const std::string& tag, const std::string& content) {
  const std::string path = make_tmp_path(tag);
  const std::int32_t fd = static_cast<std::int32_t>(::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644));
  REQUIRE(fd >= 0);
  REQUIRE(::write(fd, content.data(), content.size()) == static_cast<::ssize_t>(content.size()));
  ::close(fd);
  return path;
}

} // namespace

TEST_CASE("DOJIO_FORCE_LINUX_OLD_KERNEL runs bind/listen through the synchronous path") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;

    const std::int32_t lfd = static_cast<std::int32_t>(::socket(AF_INET, SOCK_STREAM, 0));
    REQUIRE(lfd >= 0);
    const std::int32_t one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    bool bound = false;
    engine->submit(dojio::bind(dojio::FileDescriptor{lfd}, dojio::Ipv4Endpoint::loopback(0)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::BindResult> r) {
                     REQUIRE(r.has_value());
                     CHECK(r->fd.value() == lfd);
                     bound = true;
                   });
    engine->process(Mode::Batch);
    CHECK(bound);

    bool listened = false;
    engine->submit(dojio::listen(dojio::FileDescriptor{lfd}, 16),
                   [&](dojio::RingEngine&, dojio::Result<dojio::ListenResult> r) {
                     REQUIRE(r.has_value());
                     CHECK(r->fd.value() == lfd);
                     listened = true;
                   });
    engine->process(Mode::Batch);
    CHECK(listened);
    CHECK(engine->count_operations(State::Failed) == 0);

    // the inline syscalls really took effect: a plain client can connect
    sockaddr_in addr{};
    socklen_t alen = sizeof(addr);
    REQUIRE(::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
    const std::int32_t cfd = static_cast<std::int32_t>(::socket(AF_INET, SOCK_STREAM, 0));
    REQUIRE(cfd >= 0);
    REQUIRE(::connect(cfd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);

    ::close(cfd);
    ::close(lfd);
  }
}

TEST_CASE("DOJIO_FORCE_LINUX_OLD_KERNEL runs ftruncate and pipe through the synchronous path") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string path = make_tmp_file("old_linux_kernel", "0123456789");

    dojio::FileDescriptor fd{-1};
    engine->submit(dojio::open_at(path, dojio::OpenFlag::read | dojio::OpenFlag::write),
                   [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                     REQUIRE(r.has_value());
                     fd = r->fd;
                   });
    engine->process(Mode::Batch);
    REQUIRE(fd.value() >= 0);

    // ftruncate runs inline (old kernel) and truncates the file
    engine->submit(dojio::ftruncate(fd, 4), [&](dojio::RingEngine&, dojio::Result<dojio::FtruncateResult> r) {
      REQUIRE(r.has_value());
      CHECK(r->length == 4);
    });
    engine->process(Mode::Batch);
    engine->submit(dojio::fstat(fd), [&](dojio::RingEngine&, dojio::Result<dojio::Stat> r) {
      REQUIRE(r.has_value());
      CHECK(r->size == 4);
    });
    engine->process(Mode::Batch);

    // pipe runs inline (old kernel) and yields two usable descriptors
    dojio::PipeBuffer pipe_fds{};
    engine->submit(dojio::pipe(), [&](dojio::RingEngine&, dojio::Result<dojio::PipeResult> r) {
      REQUIRE(r.has_value());
      pipe_fds = r->fds;
    });
    engine->process(Mode::Batch);
    REQUIRE(pipe_fds[0].value() >= 0);
    REQUIRE(pipe_fds[1].value() >= 0);
    REQUIRE(::write(pipe_fds[1].value(), "xy", 2) == 2);
    std::array<char, 2> buf{};
    REQUIRE(::read(pipe_fds[0].value(), buf.data(), buf.size()) == 2);
    CHECK(std::string(buf.data(), buf.size()) == "xy");

    engine->submit(dojio::close(fd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->submit(dojio::close(pipe_fds[0]), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->submit(dojio::close(pipe_fds[1]), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->process(Mode::Batch);
    CHECK(engine->count_operations(State::Failed) == 0);
    ::unlink(path.c_str());
  }
}

TEST_CASE("Batch runs inline operations chained from a completion callback") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using State = dojio::RingEngine::OperationState;
    using Mode = dojio::RingEngine::ProcessMode;
    const std::string path = make_tmp_file("batch_chained_inline", "0123456789");

    dojio::FileDescriptor fd{-1};
    bool truncated = false;
    // open_at completes on the ring; its callback chains an ftruncate, which runs
    // inline under DOJIO_FORCE_LINUX_OLD_KERNEL and must still be drained by Batch
    engine->submit(dojio::open_at(path, dojio::OpenFlag::read | dojio::OpenFlag::write),
                   [&](dojio::RingEngine& ring, dojio::Result<dojio::OpenAtResult> r) {
                     REQUIRE(r.has_value());
                     fd = r->fd;
                     ring.submit(dojio::ftruncate(fd, 4),
                                 [&](dojio::RingEngine&, dojio::Result<dojio::FtruncateResult> r2) {
                                   REQUIRE(r2.has_value());
                                   CHECK(r2->length == 4);
                                   truncated = true;
                                 });
                   });
    engine->process(Mode::Batch);
    CHECK(truncated);
    CHECK(engine->count_operations(State::Pending) == 0);
    CHECK(engine->count_operations(State::Failed) == 0);

    engine->submit(dojio::close(fd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->process(Mode::Batch);
    ::unlink(path.c_str());
  }
}

TEST_CASE("poll(max_tasks) caps inline operation dispatch") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  using State = dojio::RingEngine::OperationState;
  const std::string path = make_tmp_file("inline_max_tasks", "0123456789");
  const std::int32_t fd = static_cast<std::int32_t>(::open(path.c_str(), O_RDWR));
  REQUIRE(fd >= 0);

  std::int32_t done = 0;
  for (std::uint64_t len = 8; len >= 4; len -= 2) {
    engine->submit(dojio::ftruncate(dojio::FileDescriptor{fd}, len),
                   [&](dojio::RingEngine&, dojio::Result<dojio::FtruncateResult> r) {
                     REQUIRE(r.has_value());
                     done += 1;
                   });
  }
  CHECK(engine->count_operations(State::Pending) == 3);
  CHECK(engine->poll(1) == 1);
  CHECK(done == 1);
  CHECK(engine->count_operations(State::Pending) == 2);
  CHECK(engine->poll(1) == 1);
  CHECK(done == 2);
  CHECK(engine->count_operations(State::Pending) == 1);
  CHECK(engine->process(dojio::RingEngine::ProcessMode::Batch) == 1);
  CHECK(done == 3);
  CHECK(engine->count_operations(State::Pending) == 0);
  CHECK(engine->count_operations(State::Completed) == 3);

  ::close(fd);
  ::unlink(path.c_str());
}

TEST_CASE("DOJIO_FORCE_LINUX_OLD_KERNEL runs mkdirat through the synchronous path") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string dir = make_tmp_path("old_linux_mkdirat");

    // the old-kernel build forces the inline mkdirat(2) path
    bool created = false;
    engine->submit(dojio::mkdir_at(dir), [&](dojio::RingEngine&, dojio::Result<void> r) {
      CHECK(r.has_value());
      created = true;
    });
    engine->process(Mode::Batch);
    CHECK(created);

    struct stat st {};
    REQUIRE(::stat(dir.c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));
    CHECK(engine->count_operations(State::Failed) == 0);

    ::rmdir(dir.c_str());
  }
}

TEST_CASE("DOJIO_FORCE_LINUX_OLD_KERNEL runs mkdir_recursive through the synchronous path") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string base = make_tmp_path("old_linux_mkdir_recursive");
    REQUIRE(::mkdir(base.c_str(), 0755) == 0);
    const std::string deep = base + "/a/b/c";

    // every mkdirat of the chain is forced inline on this build
    bool done = false;
    dojio::mkdir_recursive(*engine, deep, dojio::k_default_directory_mode,
                           [&](dojio::RingEngine&, dojio::Result<void> r) {
                             REQUIRE(r.has_value());
                             done = true;
                           });
    engine->process(Mode::Batch);
    CHECK(done);
    struct stat st {};
    REQUIRE(::stat(deep.c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));
    CHECK(engine->count_operations(State::Pending) == 0);

    std::filesystem::remove_all(base);
  }
}

TEST_CASE("DOJIO_FORCE_LINUX_OLD_KERNEL runs unlinkat through the synchronous path") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string file = make_tmp_file("old_linux_unlinkat", "data");

    // the old-kernel build forces the inline unlinkat(2) path
    bool unlinked = false;
    engine->submit(dojio::unlink_at(file), [&](dojio::RingEngine&, dojio::Result<void> r) {
      CHECK(r.has_value());
      unlinked = true;
    });
    engine->process(Mode::Batch);
    CHECK(unlinked);
    struct stat st {};
    CHECK(::stat(file.c_str(), &st) != 0);
    CHECK(engine->count_operations(State::Failed) == 0);

    // and the inline AT_REMOVEDIR path for directories
    const std::string dir = make_tmp_path("old_linux_rmdirat");
    REQUIRE(::mkdir(dir.c_str(), 0755) == 0);
    bool dir_removed = false;
    engine->submit(dojio::rmdir_at(dir), [&](dojio::RingEngine&, dojio::Result<void> r) {
      CHECK(r.has_value());
      dir_removed = true;
    });
    engine->process(Mode::Batch);
    CHECK(dir_removed);
    CHECK(::stat(dir.c_str(), &st) != 0);
    CHECK(engine->count_operations(State::Failed) == 0);
  }
}

TEST_CASE("DOJIO_FORCE_LINUX_OLD_KERNEL runs send_to/recv_from through the synchronous path") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;

    auto sock = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Dgram, dojio::SocketProtocol::Udp,
                                     dojio::SocketFlag::non_block | dojio::SocketFlag::cloexec);
    REQUIRE(sock.has_value());
    const dojio::FileDescriptor fd = *sock;

    // the old-kernel build forces the inline bind(2) path; bind to an ephemeral port
    bool bound = false;
    engine->submit(dojio::bind(fd, dojio::Ipv4Endpoint::loopback(0)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::BindResult> r) {
                     REQUIRE(r.has_value());
                     bound = true;
                   });
    engine->process(Mode::Batch);
    REQUIRE(bound);
    sockaddr_in sa{};
    socklen_t len = sizeof(sa);
    REQUIRE(::getsockname(fd.value(), reinterpret_cast<sockaddr*>(&sa), &len) == 0);
    const std::uint16_t port = ntohs(sa.sin_port);
    REQUIRE(port != 0);

    // the old-kernel build forces the inline sendmsg(2)/recvmsg(2) path; the inline
    // recvmsg runs synchronously, so the datagram is sent first (the ring path queues
    // the recv and it completes when the datagram arrives)
    std::string received;
    dojio::IpEndpoint peer{};
    std::uint64_t sent = 0;
    engine->submit(
        dojio::send_to(fd, std::vector<std::byte>{std::byte{'i'}, std::byte{'n'}, std::byte{'l'}, std::byte{'!'}},
                       dojio::Ipv4Endpoint::loopback(port)),
        [&](dojio::RingEngine&, dojio::Result<dojio::SendToResult<std::vector<std::byte>>> r) {
          REQUIRE(r.has_value());
          sent = r->size;
        });
    engine->process(Mode::Batch);
    CHECK(sent == 4);
    engine->submit(dojio::recv_from(fd, std::vector<std::byte>(64)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::RecvFromResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     peer = r->peer;
                     received = std::string{reinterpret_cast<const char*>(r->buffer.data()), r->size};
                   });
    engine->process(Mode::Batch);
    CHECK(received == "inl!");
    REQUIRE(std::holds_alternative<dojio::Ipv4Endpoint>(peer));
    CHECK(std::get<dojio::Ipv4Endpoint>(peer).address == 0x7F000001u);
    CHECK(std::get<dojio::Ipv4Endpoint>(peer).port == port);
    CHECK(engine->count_operations(State::Failed) == 0);
  }
}
