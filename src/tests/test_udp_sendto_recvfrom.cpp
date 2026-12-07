// Tests for the unconnected datagram operations: dojio::send_to / dojio::recv_from
// (IORING_OP_SENDMSG / IORING_OP_RECVMSG on a recent kernel). The inline syscall path
// of the same operations is covered by dojio_old_linux_compat_tests
// (DOJIO_FORCE_LINUX_OLD_KERNEL).

#include <doctest/doctest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include <dojio/result.hpp>
#include <dojio/ring_engine.hpp>

namespace {

std::vector<std::byte> to_bytes(std::string_view s) {
  return {reinterpret_cast<const std::byte*>(s.data()), reinterpret_cast<const std::byte*>(s.data()) + s.size()};
}

std::string to_string(const std::vector<std::byte>& b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }

/// Binds fd to the loopback endpoint of its family on an ephemeral port through the
/// engine and returns the bound port.
template <typename Endpoint>
std::uint16_t bind_loopback(dojio::RingEngine& engine, dojio::FileDescriptor fd, Endpoint endpoint) {
  bool bound = false;
  engine.submit(dojio::bind(fd, endpoint), [&](dojio::RingEngine&, dojio::Result<dojio::BindResult> r) {
    REQUIRE(r.has_value());
    bound = true;
  });
  engine.process(dojio::RingEngine::ProcessMode::Batch);
  REQUIRE(bound);
  sockaddr_storage ss{};
  socklen_t len = sizeof(ss);
  REQUIRE(::getsockname(fd.value(), reinterpret_cast<sockaddr*>(&ss), &len) == 0);
  if constexpr (std::is_same_v<Endpoint, dojio::Ipv4Endpoint>) {
    return ntohs(reinterpret_cast<const sockaddr_in*>(&ss)->sin_port);
  } else {
    return ntohs(reinterpret_cast<const sockaddr_in6*>(&ss)->sin6_port);
  }
}

} // namespace

TEST_CASE("send_to / recv_from over loopback UDP (IPv4)") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;

    auto sock = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Dgram,
                                     dojio::SocketProtocol::Udp, dojio::SocketFlag::NonBlock | dojio::SocketFlag::CloExec);
    REQUIRE(sock.has_value());
    const dojio::FileDescriptor fd = *sock;
    const std::uint16_t port = bind_loopback(*engine, fd, dojio::Ipv4Endpoint::loopback(0));
    REQUIRE(port != 0);

    std::string received;
    std::uint64_t received_size = 0;
    dojio::IpEndpoint peer{};
    std::uint64_t sent = 0;
    engine->submit(dojio::recv_from(fd, std::vector<std::byte>(64)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::RecvFromResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     received_size = r->size;
                     peer = r->peer;
                     received = to_string(r->buffer);
                   });
    engine->submit(dojio::send_to(fd, to_bytes("ping"), dojio::Ipv4Endpoint::loopback(port)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::SendToResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     sent = r->size;
                   });
    engine->process(Mode::Batch);

    CHECK(sent == 4);
    CHECK(received_size == 4);
    CHECK(received == "ping");
    // the datagram came from the same socket's bound loopback endpoint
    REQUIRE(std::holds_alternative<dojio::Ipv4Endpoint>(peer));
    const auto& peer4 = std::get<dojio::Ipv4Endpoint>(peer);
    CHECK(peer4.address == 0x7F000001u);
    CHECK(peer4.port == port);
    CHECK(engine->count_operations(dojio::RingEngine::OperationState::Completed) == 3);
  }
}

TEST_CASE("send_to / recv_from over loopback UDP (IPv6)") {
  auto probe = dojio::create_socket(dojio::AddressFamily::Inet6, dojio::SocketType::Dgram, dojio::SocketProtocol::Udp,
                                    dojio::SocketFlag::NonBlock | dojio::SocketFlag::CloExec);
  if (!probe.has_value()) {
    MESSAGE("IPv6 is not available on this system: skipping the IPv6 send_to/recv_from test");
    return;
  }

  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;

    auto sock = dojio::create_socket(dojio::AddressFamily::Inet6, dojio::SocketType::Dgram,
                                     dojio::SocketProtocol::Udp, dojio::SocketFlag::NonBlock | dojio::SocketFlag::CloExec);
    REQUIRE(sock.has_value());
    const dojio::FileDescriptor fd = *sock;
    const std::uint16_t port = bind_loopback(*engine, fd, dojio::Ipv6Endpoint::loopback(0));
    REQUIRE(port != 0);

    std::string received;
    dojio::IpEndpoint peer{};
    std::uint64_t sent = 0;
    engine->submit(dojio::recv_from(fd, std::vector<std::byte>(64)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::RecvFromResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     peer = r->peer;
                     received = to_string(r->buffer);
                   });
    engine->submit(dojio::send_to(fd, to_bytes("pong6"), dojio::Ipv6Endpoint::loopback(port)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::SendToResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     sent = r->size;
                   });
    engine->process(Mode::Batch);

    CHECK(sent == 5);
    CHECK(received == "pong6");
    REQUIRE(std::holds_alternative<dojio::Ipv6Endpoint>(peer));
    const auto& peer6 = std::get<dojio::Ipv6Endpoint>(peer);
    CHECK(peer6 == dojio::Ipv6Endpoint::loopback(port));
  }
}

TEST_CASE("recv_from reports the actual peer port of a distinct sender") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  using Mode = dojio::RingEngine::ProcessMode;

  auto receiver = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Dgram,
                                       dojio::SocketProtocol::Udp, dojio::SocketFlag::NonBlock);
  auto sender = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Dgram,
                                     dojio::SocketProtocol::Udp, dojio::SocketFlag::NonBlock);
  REQUIRE(receiver.has_value());
  REQUIRE(sender.has_value());
  const dojio::FileDescriptor rfd = *receiver;
  const dojio::FileDescriptor sfd = *sender;
  const std::uint16_t rport = bind_loopback(*engine, rfd, dojio::Ipv4Endpoint::loopback(0));
  const std::uint16_t sport = bind_loopback(*engine, sfd, dojio::Ipv4Endpoint::loopback(0));

  dojio::IpEndpoint peer{};
  std::string received;
  engine->submit(dojio::recv_from(rfd, std::vector<std::byte>(64)),
                 [&](dojio::RingEngine&, dojio::Result<dojio::RecvFromResult<std::vector<std::byte>>> r) {
                   REQUIRE(r.has_value());
                   peer = r->peer;
                   received = to_string(r->buffer);
                 });
  engine->submit(dojio::send_to(sfd, to_bytes("hello"), dojio::Ipv4Endpoint::loopback(rport)),
                 [](dojio::RingEngine&, dojio::Result<dojio::SendToResult<std::vector<std::byte>>> r) {
                   REQUIRE(r.has_value());
                 });
  engine->process(Mode::Batch);

  CHECK(received == "hello");
  REQUIRE(std::holds_alternative<dojio::Ipv4Endpoint>(peer));
  const auto& peer4 = std::get<dojio::Ipv4Endpoint>(peer);
  CHECK(peer4.address == 0x7F000001u);
  CHECK(peer4.port == sport);
}
