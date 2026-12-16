#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <dojio/buffer.hpp>
#include <dojio/operations.hpp>
#include <dojio/ring_engine.hpp>

// StaticBuffer satisfies the buffer concept accepted by the operations
static_assert(dojio::BufferLike<dojio::StaticBuffer<64>>);
static_assert(dojio::BufferLike<dojio::AcceptBuffer>);
static_assert(dojio::BufferLike<std::vector<std::byte>>);

TEST_CASE("StaticBuffer is a fixed-size buffer") {
  dojio::StaticBuffer<64> buf;
  CHECK(buf.size() == 64);
  CHECK(buf.data() != nullptr);
  CHECK(buf.span().size() == 64);
  buf.data()[0] = std::byte{0xAB};
  CHECK(buf.span()[0] == std::byte{0xAB});

  dojio::AcceptBuffer accept_buf;
  CHECK(accept_buf.size() == dojio::k_sockaddr_storage_size);
  CHECK(dojio::k_sockaddr_storage_size == 128);
}

TEST_CASE("every operation embeds its buffer and exposes its result aliases") {
  const dojio::FileDescriptor fd{7};
  const std::vector<std::byte> buffer(4);

  constexpr auto private_mode =
      dojio::FileMode::owner_read | dojio::FileMode::owner_write | dojio::FileMode::owner_exec;

  const auto open = dojio::open("/tmp/some_file", dojio::OpenFlag::read | dojio::OpenFlag::write, private_mode);
  CHECK(open.dirfd == dojio::FileDescriptor{dojio::k_at_fdcwd});
  CHECK(open.path == "/tmp/some_file");
  CHECK(open.flags == (dojio::OpenFlag::read | dojio::OpenFlag::write));
  CHECK(open.mode == private_mode);
  const auto open_default_mode = dojio::open("/tmp/some_file", dojio::OpenFlag::read);
  CHECK(open_default_mode.mode == dojio::k_default_file_mode);
  const auto openat = dojio::open_at(fd, "/tmp/some_file", dojio::OpenFlag::read);
  CHECK(openat.dirfd == fd);
  CHECK(openat.path == "/tmp/some_file");
  CHECK(openat.flags == dojio::OpenFlag::read);
  CHECK(openat.mode == dojio::k_default_file_mode);

  const auto mkdir_cwd = dojio::mkdir("/tmp/some_dir", private_mode);
  CHECK(mkdir_cwd.dirfd == dojio::FileDescriptor{dojio::k_at_fdcwd});
  CHECK(mkdir_cwd.path == "/tmp/some_dir");
  CHECK(mkdir_cwd.mode == private_mode);
  const auto mkdir_default_mode = dojio::mkdir("/tmp/some_dir");
  CHECK(mkdir_default_mode.mode == dojio::k_default_directory_mode);
  const auto mkdirat = dojio::mkdir_at(fd, "/tmp/some_dir", private_mode);
  CHECK(mkdirat.dirfd == fd);
  CHECK(mkdirat.path == "/tmp/some_dir");
  CHECK(mkdirat.mode == private_mode);

  const auto unlink_cwd = dojio::unlink("/tmp/some_file");
  CHECK(unlink_cwd.dirfd == dojio::FileDescriptor{dojio::k_at_fdcwd});
  CHECK(unlink_cwd.path == "/tmp/some_file");
  CHECK(unlink_cwd.flags.none());
  const auto unlinkat = dojio::unlink_at(fd, "/tmp/some_file", dojio::UnlinkFlag::remove_dir);
  CHECK(unlinkat.dirfd == fd);
  CHECK(unlinkat.path == "/tmp/some_file");
  CHECK(unlinkat.flags == dojio::UnlinkFlag::remove_dir);
  const auto rmdir_cwd = dojio::rmdir("/tmp/some_dir");
  CHECK(rmdir_cwd.dirfd == dojio::FileDescriptor{dojio::k_at_fdcwd});
  CHECK(rmdir_cwd.path == "/tmp/some_dir");
  CHECK(rmdir_cwd.flags == dojio::UnlinkFlag::remove_dir);
  const auto rmdirat = dojio::rmdir_at(fd, "/tmp/some_dir");
  CHECK(rmdirat.dirfd == fd);
  CHECK(rmdirat.flags == dojio::UnlinkFlag::remove_dir);

  // the buffer is a member of the operation struct
  CHECK(dojio::read(fd, buffer).fd == fd);
  CHECK(dojio::read(fd, buffer).buffer.size() == 4);
  CHECK(dojio::pread(fd, 42, buffer).fd == fd);
  CHECK(dojio::pread(fd, 42, buffer).offset == 42);
  CHECK(dojio::write(fd, buffer).fd == fd);
  CHECK(dojio::pwrite(fd, 8, buffer).fd == fd);
  CHECK(dojio::pwrite(fd, 8, buffer).offset == 8);
  const auto ftruncate = dojio::ftruncate(fd, 4096);
  CHECK(ftruncate.fd == fd);
  CHECK(ftruncate.length == 4096);
  CHECK(dojio::pipe(dojio::PipeFlag::cloexec).flags == dojio::PipeFlag::cloexec);
  CHECK(dojio::fstat(fd).fd == fd);
  CHECK(dojio::close(fd).fd == fd);
  CHECK(dojio::listen(fd, 128).backlog == 128);
  const auto accept = dojio::accept(fd, dojio::SocketFlag::cloexec);
  CHECK(accept.fd == fd);
  CHECK(accept.flags == dojio::SocketFlag::cloexec);
  CHECK(accept.addr_len == 0);
  CHECK(dojio::send(fd, buffer, dojio::MessageFlag::no_signal).flags == dojio::MessageFlag::no_signal);
  CHECK(dojio::send(fd, buffer).flags.none());
  CHECK(dojio::recv(fd, buffer).fd == fd);

  const auto timeout = dojio::timeout(std::chrono::milliseconds(1500));
  CHECK(timeout.ts.sec == 1);
  CHECK(timeout.ts.nsec == 500000000);

  // every operation exposes a result_value struct and a tl::expected result alias
  static_assert(
      std::is_same_v<dojio::ReadOp<std::vector<std::byte>>::result_value, dojio::ReadResult<std::vector<std::byte>>>);
  static_assert(std::is_same_v<dojio::TimeoutOp::result_value, dojio::TimeoutResult>);
  static_assert(std::is_same_v<dojio::OpenAtOp::result_value, dojio::OpenAtResult>);
  static_assert(dojio::OperationType<dojio::ReadOp<std::vector<std::byte>>>);
  static_assert(dojio::OperationType<dojio::TimeoutOp>);
}

// every operation exposes a result_value struct and a tl::expected result alias
static_assert(dojio::OperationType<dojio::OpenAtOp>);
static_assert(dojio::OperationType<dojio::MkdirAtOp>);
static_assert(std::is_same_v<dojio::MkdirAtOp::result_value, void>);
static_assert(dojio::OperationType<dojio::UnlinkAtOp>);
static_assert(std::is_same_v<dojio::UnlinkAtOp::result_value, void>);
static_assert(dojio::OperationType<dojio::ReadOp<std::vector<std::byte>>>);
static_assert(dojio::OperationType<dojio::PreadOp<std::vector<std::byte>>>);
static_assert(dojio::OperationType<dojio::WriteOp<std::vector<std::byte>>>);
static_assert(dojio::OperationType<dojio::PwriteOp<std::vector<std::byte>>>);
static_assert(dojio::OperationType<dojio::FtruncateOp>);
static_assert(dojio::OperationType<dojio::PipeOp>);
static_assert(dojio::OperationType<dojio::FstatOp>);
static_assert(dojio::OperationType<dojio::CloseOp>);
static_assert(dojio::OperationType<dojio::ListenOp>);
static_assert(dojio::OperationType<dojio::AcceptOp>);
static_assert(dojio::OperationType<dojio::SendOp<std::vector<std::byte>>>);
static_assert(dojio::OperationType<dojio::RecvOp<std::vector<std::byte>>>);
static_assert(dojio::OperationType<dojio::FsyncOp>);
static_assert(dojio::OperationType<dojio::BindOp>);
static_assert(dojio::OperationType<dojio::ConnectOp>);
static_assert(dojio::OperationType<dojio::TimeoutOp>);
// the operations with no caller buffer declare no `buffer` member at all, which the
// buffer detection reports as a monostate
static_assert(!dojio::BufferedOperation<dojio::OpenAtOp>);
static_assert(!dojio::BufferedOperation<dojio::MkdirAtOp>);
static_assert(!dojio::BufferedOperation<dojio::UnlinkAtOp>);
static_assert(!dojio::BufferedOperation<dojio::FtruncateOp>);
static_assert(!dojio::BufferedOperation<dojio::PipeOp>);
static_assert(!dojio::BufferedOperation<dojio::FstatOp>);
static_assert(!dojio::BufferedOperation<dojio::CloseOp>);
static_assert(!dojio::BufferedOperation<dojio::ListenOp>);
static_assert(!dojio::BufferedOperation<dojio::AcceptOp>);
static_assert(!dojio::BufferedOperation<dojio::FsyncOp>);
static_assert(!dojio::BufferedOperation<dojio::BindOp>);
static_assert(!dojio::BufferedOperation<dojio::ConnectOp>);
static_assert(!dojio::BufferedOperation<dojio::TimeoutOp>);
static_assert(std::is_same_v<dojio::operation_buffer_t<dojio::FstatOp>, std::monostate>);
static_assert(std::is_same_v<dojio::operation_buffer_t<dojio::MkdirAtOp>, std::monostate>);
static_assert(std::is_same_v<dojio::operation_buffer_t<dojio::UnlinkAtOp>, std::monostate>);
static_assert(std::is_same_v<dojio::operation_buffer_t<dojio::PipeOp>, std::monostate>);
static_assert(std::is_same_v<dojio::operation_buffer_t<dojio::AcceptOp>, std::monostate>);

// the operations taking a caller buffer expose its type through the same detection
static_assert(dojio::BufferedOperation<dojio::ReadOp<std::vector<std::byte>>>);
static_assert(dojio::BufferedOperation<dojio::WriteOp<std::vector<std::byte>>>);
static_assert(dojio::BufferedOperation<dojio::SendOp<std::vector<std::byte>>>);
static_assert(dojio::BufferedOperation<dojio::RecvOp<std::vector<std::byte>>>);
static_assert(std::is_same_v<dojio::operation_buffer_t<dojio::ReadOp<std::vector<std::byte>>>, std::vector<std::byte>>);
static_assert(
    std::is_same_v<dojio::operation_buffer_t<dojio::PwriteOp<dojio::StaticBuffer<16>>>, dojio::StaticBuffer<16>>);

// no operation wastes space on a placeholder buffer member: a TimeoutOp is exactly its
// Timespec and a CloseOp exactly its FileDescriptor
static_assert(sizeof(dojio::TimeoutOp) == sizeof(dojio::Timespec));
static_assert(sizeof(dojio::CloseOp) == sizeof(dojio::FileDescriptor));

#if defined(__linux__)
TEST_CASE("supports_op reports the opcodes the running kernel exposes") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  // READ and TIMEOUT have been part of io_uring since it appeared in Linux 5.1:
  // every kernel that can create a ring exposes them (IORING_REGISTER_PROBE)
  CHECK(engine->supports_op(dojio::IoOp::Read));
  CHECK(engine->supports_op(dojio::IoOp::Timeout));
  CHECK(engine->capabilities().has(dojio::OpCapabilities::bind_listen) ==
        (engine->supports_op(dojio::IoOp::Bind) && engine->supports_op(dojio::IoOp::Listen)));
  CHECK(engine->capabilities().has(dojio::OpCapabilities::ftruncate) == engine->supports_op(dojio::IoOp::Ftruncate));
  CHECK(engine->capabilities().has(dojio::OpCapabilities::pipe) == engine->supports_op(dojio::IoOp::Pipe));
  CHECK(engine->capabilities().has(dojio::OpCapabilities::mkdir) == engine->supports_op(dojio::IoOp::MkdirAt));
  CHECK(engine->capabilities().has(dojio::OpCapabilities::unlink) == engine->supports_op(dojio::IoOp::UnlinkAt));
}
#endif

TEST_CASE("Accept embeds its peer-address buffer transparently") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    CHECK(engine->sqpoll_enabled() == sqpoll);
    using Mode = dojio::RingEngine::ProcessMode;

    const std::int32_t lfd = static_cast<std::int32_t>(::socket(AF_INET, SOCK_STREAM, 0));
    REQUIRE(lfd >= 0);
    const std::int32_t one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    // bind through the RingEngine (inline Bind operation)
    bool bound = false;
    engine->submit(dojio::bind(dojio::FileDescriptor{lfd}, dojio::Ipv4Endpoint::loopback(0)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::BindResult> r) {
                     REQUIRE(r.has_value());
                     CHECK(r->fd.value() == lfd);
                     bound = true;
                   });
    engine->process(Mode::Batch);
    CHECK(bound);

    sockaddr_in addr{};
    socklen_t alen = sizeof(addr);
    REQUIRE(::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);

    engine->submit(dojio::listen(dojio::FileDescriptor{lfd}, 16),
                   [](dojio::RingEngine&, dojio::Result<dojio::ListenResult>) {});
    engine->process(Mode::Batch);

    const std::int32_t cfd = static_cast<std::int32_t>(::socket(AF_INET, SOCK_STREAM, 0));
    REQUIRE(cfd >= 0);
    REQUIRE(::connect(cfd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);

    dojio::FileDescriptor accepted{-1};
    engine->submit(dojio::accept(dojio::FileDescriptor{lfd}),
                   [&](dojio::RingEngine&, dojio::Result<dojio::AcceptResult> r) {
                     REQUIRE(r.has_value());
                     accepted = r->fd;
                   });
    engine->process(Mode::Batch);
    REQUIRE(accepted.value() >= 0);

    // the peer address was captured by the operation's embedded buffer: verify the
    // connection through the accepted descriptor
    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    REQUIRE(::getpeername(accepted.value(), reinterpret_cast<sockaddr*>(&peer), &plen) == 0);
    CHECK(peer.sin_family == AF_INET);

    engine->submit(dojio::close(accepted), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->process(Mode::Batch);
    ::close(cfd);
    ::close(lfd);
  }
}

static_assert(dojio::BufferLike<std::string_view>);
static_assert(!dojio::MutableBufferLike<std::string_view>);
static_assert(dojio::MutableBufferLike<std::vector<std::byte>>);
static_assert(dojio::MutableBufferLike<std::vector<std::uint32_t>>);

TEST_CASE("pread/pwrite reject sentinel offset and resize typed element buffers accurately") {
  const dojio::FileDescriptor dummy_fd{0};
  const std::uint64_t sentinel = ~std::uint64_t{0};
  CHECK_THROWS_AS(static_cast<void>(dojio::pread(dummy_fd, sentinel, std::vector<std::byte>(4))), std::logic_error);
  CHECK_THROWS_AS(static_cast<void>(dojio::pwrite(dummy_fd, sentinel, std::vector<std::byte>(4))), std::logic_error);

  const std::string path = (std::filesystem::temp_directory_path() / "dojio_typed_pread_test").string();
  const std::int32_t fd = static_cast<std::int32_t>(::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644));
  REQUIRE(fd >= 0);
  const std::array<std::uint32_t, 3> payload{0x11223344U, 0x55667788U, 0x99AABBCCU};
  REQUIRE(::write(fd, payload.data(), payload.size() * sizeof(std::uint32_t)) ==
          static_cast<ssize_t>(payload.size() * sizeof(std::uint32_t)));

  auto engine_res = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(engine_res.has_value());
  auto engine = std::move(engine_res).value();

  std::vector<std::uint32_t> out;
  std::uint64_t bytes = 0;
  engine->submit(dojio::pread(dojio::FileDescriptor{fd}, 0, std::vector<std::uint32_t>(8)),
                 [&](dojio::RingEngine&, dojio::Result<dojio::PreadResult<std::vector<std::uint32_t>>> r) {
                   REQUIRE(r.has_value());
                   bytes = r->size;
                   out = std::move(r->buffer);
                 });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(bytes == 12U);
  REQUIRE(out.size() == 3U);
  CHECK(out[0] == payload[0]);
  CHECK(out[1] == payload[1]);
  CHECK(out[2] == payload[2]);

  ::close(fd);
  ::unlink(path.c_str());
}
