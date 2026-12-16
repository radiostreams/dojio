// Tests for the synchronous, POSIX-backed dojio::blocking namespace. Unlike the
// RingEngine tests, nothing here creates an io_uring instance: every operation runs
// the plain blocking syscall on the test thread.

#include <doctest/doctest.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fmt/format.h>
#include <limits>
#include <memory_resource>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <dojio/blocking.hpp>
#include <dojio/dir.hpp>
#include <dojio/memory_pool.hpp>
#include <dojio/operations.hpp>
#include <dojio/socket.hpp>

namespace {

std::string make_tmp_path(const std::string& tag) {
  static std::int32_t counter = 0;
  counter += 1;
  return (std::filesystem::temp_directory_path() / fmt::format("dojio_blocking_{}_{}_{}", tag, ::getpid(), counter))
      .string();
}

std::vector<std::byte> to_bytes(std::string_view s) {
  return {reinterpret_cast<const std::byte*>(s.data()), reinterpret_cast<const std::byte*>(s.data()) + s.size()};
}

std::string to_string(const std::vector<std::byte>& b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }

/// Creates a unique temporary directory, removed on destruction.
class TempDir {
public:
  explicit TempDir(std::string_view tag) {
    path_ = make_tmp_path(std::string{tag});
    std::filesystem::create_directories(path_);
  }

  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  TempDir(TempDir&&) = delete;
  TempDir& operator=(TempDir&&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const { return path_; }

  void file(std::string_view name) const {
    const std::filesystem::path full = path_ / name;
    std::filesystem::create_directories(full.parent_path());
    const std::int32_t fd = static_cast<std::int32_t>(::open(full.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644));
    REQUIRE(fd >= 0);
    static_cast<void>(::close(fd));
  }

  void directory(std::string_view name) const { std::filesystem::create_directories(path_ / name); }

private:
  std::filesystem::path path_;
};

} // namespace

// The blocking functions must return exactly the same Result<> type as the one
// delivered to the asynchronous completion callback.
static_assert(std::is_same_v<decltype(dojio::blocking::open_at("x", dojio::OpenFlag::read)), dojio::OpenAtOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::mkdir_at("x")), dojio::MkdirAtOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::rmdir_at("x")), dojio::UnlinkAtOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::fstat(dojio::FileDescriptor{})), dojio::FstatOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::fsync(dojio::FileDescriptor{})), dojio::FsyncOp::result>);
static_assert(
    std::is_same_v<decltype(dojio::blocking::ftruncate(dojio::FileDescriptor{}, 0)), dojio::FtruncateOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::pipe()), dojio::PipeOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::close(dojio::FileDescriptor{})), dojio::CloseOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::listen(dojio::FileDescriptor{}, 1)), dojio::ListenOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::accept(dojio::FileDescriptor{})), dojio::AcceptOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::bind(dojio::FileDescriptor{}, dojio::Ipv4Endpoint{})),
                             dojio::BindOp::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::connect(dojio::FileDescriptor{}, dojio::Ipv4Endpoint{})),
                             dojio::ConnectOp::result>);

static_assert(std::is_same_v<decltype(dojio::blocking::read(dojio::FileDescriptor{}, std::vector<std::byte>{})),
                             dojio::ReadOp<std::vector<std::byte>>::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::pread(dojio::FileDescriptor{}, 0, std::vector<std::byte>{})),
                             dojio::PreadOp<std::vector<std::byte>>::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::write(dojio::FileDescriptor{}, std::vector<std::byte>{})),
                             dojio::WriteOp<std::vector<std::byte>>::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::pwrite(dojio::FileDescriptor{}, 0, std::vector<std::byte>{})),
                             dojio::PwriteOp<std::vector<std::byte>>::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::send(dojio::FileDescriptor{}, std::vector<std::byte>{})),
                             dojio::SendOp<std::vector<std::byte>>::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::recv(dojio::FileDescriptor{}, std::vector<std::byte>{})),
                             dojio::RecvOp<std::vector<std::byte>>::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::send_to(dojio::FileDescriptor{}, std::vector<std::byte>{},
                                                               dojio::Ipv4Endpoint{})),
                             dojio::SendToOp<std::vector<std::byte>>::result>);
static_assert(std::is_same_v<decltype(dojio::blocking::recv_from(dojio::FileDescriptor{}, std::vector<std::byte>{})),
                             dojio::RecvFromOp<std::vector<std::byte>>::result>);

TEST_CASE("blocking file round trip: open/write/pwrite/pread/read/fstat/ftruncate/fsync/close") {
  const std::string path = make_tmp_path("file");

  auto opened = dojio::blocking::open_at(
      path, dojio::OpenFlag::read | dojio::OpenFlag::write | dojio::OpenFlag::create | dojio::OpenFlag::truncate,
      dojio::k_default_file_mode);
  REQUIRE(opened.has_value());
  const dojio::FileDescriptor fd = opened->fd;
  REQUIRE(fd.value() >= 0);

  auto written = dojio::blocking::write(fd, to_bytes("hello world"));
  REQUIRE(written.has_value());
  CHECK(written->size == 11);

  auto pwritten = dojio::blocking::pwrite(fd, 6, to_bytes("dojio"));
  REQUIRE(pwritten.has_value());
  CHECK(pwritten->size == 5);
  CHECK(pwritten->offset == 6);

  auto pread = dojio::blocking::pread(fd, 0, std::vector<std::byte>(32));
  REQUIRE(pread.has_value());
  CHECK(pread->size == 11);
  CHECK(to_string(pread->buffer) == "hello dojio");
  CHECK(pread->offset == 0);

  // read() consumes the file position (still 11 after write; pread/pwrite do not move it)
  REQUIRE(::lseek(fd.value(), 0, SEEK_SET) == 0);
  auto read = dojio::blocking::read(fd, std::vector<std::byte>(5));
  REQUIRE(read.has_value());
  CHECK(read->size == 5);
  CHECK(to_string(read->buffer) == "hello");

  auto stat = dojio::blocking::fstat(fd);
  REQUIRE(stat.has_value());
  CHECK(stat->size == 11);

  auto truncated = dojio::blocking::ftruncate(fd, 5);
  REQUIRE(truncated.has_value());
  CHECK(truncated->length == 5);
  auto stat_after = dojio::blocking::fstat(fd);
  REQUIRE(stat_after.has_value());
  CHECK(stat_after->size == 5);

  CHECK(dojio::blocking::fsync(fd).has_value());
  CHECK(dojio::blocking::fsync(fd, /*use_datasync=*/true).has_value());

  CHECK(dojio::blocking::close(fd).has_value());
  std::error_code error;
  std::filesystem::remove(path, error);
}

TEST_CASE("blocking open_at reports the mapped I/O error") {
  const std::string path = make_tmp_path("missing");
  auto opened = dojio::blocking::open_at(path, dojio::OpenFlag::read);
  REQUIRE_FALSE(opened.has_value());
  const auto* io_error = std::get_if<dojio::IoError>(&opened.error());
  REQUIRE(io_error != nullptr);
  CHECK(io_error->value == -ENOENT);
}

TEST_CASE("blocking mkdir_at / unlink_at / rmdir_at") {
  const std::string root = make_tmp_path("dir");
  REQUIRE(dojio::blocking::mkdir_at(root).has_value());

  // a second mkdir on the same path maps EEXIST
  auto again = dojio::blocking::mkdir_at(root);
  REQUIRE_FALSE(again.has_value());
  CHECK(std::get<dojio::IoError>(again.error()).value == -EEXIST);

  const std::string file = root + "/file";
  const dojio::FileDescriptor fd =
      dojio::FileDescriptor{static_cast<std::int32_t>(::open(file.c_str(), O_CREAT | O_WRONLY, 0644))};
  REQUIRE(fd.value() >= 0);
  static_cast<void>(::close(fd.value()));
  CHECK(dojio::blocking::unlink_at(file).has_value());
  CHECK_FALSE(std::filesystem::exists(file));

  // rmdir_at removes an empty directory, and reports ENOENT when it does not exist
  CHECK(dojio::blocking::rmdir_at(root).has_value());
  auto missing = dojio::blocking::rmdir_at(root);
  REQUIRE_FALSE(missing.has_value());
  CHECK(std::get<dojio::IoError>(missing.error()).value == -ENOENT);
}

TEST_CASE("blocking pipe transfers data between the two ends") {
  auto piped = dojio::blocking::pipe();
  REQUIRE(piped.has_value());
  const dojio::FileDescriptor read_fd = piped->fds[0];
  const dojio::FileDescriptor write_fd = piped->fds[1];
  REQUIRE(read_fd.value() >= 0);
  REQUIRE(write_fd.value() >= 0);
  CHECK(read_fd.value() != write_fd.value());

  auto written = dojio::blocking::write(write_fd, to_bytes("data"));
  REQUIRE(written.has_value());
  CHECK(written->size == 4);

  auto read = dojio::blocking::read(read_fd, std::vector<std::byte>(16));
  REQUIRE(read.has_value());
  CHECK(to_string(read->buffer) == "data");

  CHECK(dojio::blocking::close(read_fd).has_value());
  CHECK(dojio::blocking::close(write_fd).has_value());
}

TEST_CASE("blocking send/recv over a socketpair") {
  std::array<std::int32_t, 2> sv{};
  REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv.data()) == 0);
  const dojio::FileDescriptor left{sv[0]};
  const dojio::FileDescriptor right{sv[1]};

  auto sent = dojio::blocking::send(left, to_bytes("ping"));
  REQUIRE(sent.has_value());
  CHECK(sent->size == 4);

  auto received = dojio::blocking::recv(right, std::vector<std::byte>(64));
  REQUIRE(received.has_value());
  CHECK(to_string(received->buffer) == "ping");

  CHECK(dojio::blocking::close(left).has_value());
  CHECK(dojio::blocking::close(right).has_value());
}

TEST_CASE("blocking bind/listen/accept/connect over loopback TCP") {
  auto server = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Stream, dojio::SocketProtocol::Tcp);
  REQUIRE(server.has_value());

  auto bound = dojio::blocking::bind(server.value(), dojio::Ipv4Endpoint::loopback(0));
  REQUIRE(bound.has_value());

  sockaddr_in addr{};
  socklen_t addr_len = sizeof(addr);
  REQUIRE(::getsockname(server->value(), reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0);
  const std::uint16_t port = ntohs(addr.sin_port);
  REQUIRE(port != 0);

  auto listening = dojio::blocking::listen(server.value(), 16);
  REQUIRE(listening.has_value());
  CHECK(listening->backlog == 16);

  auto client = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Stream, dojio::SocketProtocol::Tcp);
  REQUIRE(client.has_value());
  auto connected = dojio::blocking::connect(client.value(), dojio::Ipv4Endpoint::loopback(port));
  REQUIRE(connected.has_value());
  CHECK(connected->fd == client.value());

  auto accepted = dojio::blocking::accept(server.value());
  REQUIRE(accepted.has_value());
  const dojio::FileDescriptor connection = accepted->fd;
  REQUIRE(connection.value() >= 0);
  REQUIRE(accepted->peer.has_value());
  REQUIRE(std::holds_alternative<dojio::Ipv4Endpoint>(*accepted->peer));
  CHECK(std::get<dojio::Ipv4Endpoint>(*accepted->peer).address == dojio::Ipv4Endpoint::loopback(0).address);
  CHECK(std::get<dojio::Ipv4Endpoint>(*accepted->peer).port != 0);

  auto sent = dojio::blocking::send(client.value(), to_bytes("hello"));
  REQUIRE(sent.has_value());
  CHECK(sent->size == 5);
  auto received = dojio::blocking::recv(connection, std::vector<std::byte>(64));
  REQUIRE(received.has_value());
  CHECK(to_string(received->buffer) == "hello");

  CHECK(dojio::blocking::close(connection).has_value());
  CHECK(dojio::blocking::close(client.value()).has_value());
  CHECK(dojio::blocking::close(server.value()).has_value());
}

TEST_CASE("blocking send_to / recv_from over loopback UDP") {
  auto receiver =
      dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Dgram, dojio::SocketProtocol::Udp);
  auto sender = dojio::create_socket(dojio::AddressFamily::Inet, dojio::SocketType::Dgram, dojio::SocketProtocol::Udp);
  REQUIRE(receiver.has_value());
  REQUIRE(sender.has_value());

  REQUIRE(dojio::blocking::bind(receiver.value(), dojio::Ipv4Endpoint::loopback(0)).has_value());
  REQUIRE(dojio::blocking::bind(sender.value(), dojio::Ipv4Endpoint::loopback(0)).has_value());

  sockaddr_in receiver_addr{};
  socklen_t receiver_len = sizeof(receiver_addr);
  REQUIRE(::getsockname(receiver->value(), reinterpret_cast<sockaddr*>(&receiver_addr), &receiver_len) == 0);
  sockaddr_in sender_addr{};
  socklen_t sender_len = sizeof(sender_addr);
  REQUIRE(::getsockname(sender->value(), reinterpret_cast<sockaddr*>(&sender_addr), &sender_len) == 0);

  auto sent = dojio::blocking::send_to(sender.value(), to_bytes("datagram"),
                                       dojio::Ipv4Endpoint::loopback(ntohs(receiver_addr.sin_port)));
  REQUIRE(sent.has_value());
  CHECK(sent->size == 8);

  auto received = dojio::blocking::recv_from(receiver.value(), std::vector<std::byte>(64));
  REQUIRE(received.has_value());
  CHECK(to_string(received->buffer) == "datagram");
  REQUIRE(std::holds_alternative<dojio::Ipv4Endpoint>(received->peer));
  CHECK(std::get<dojio::Ipv4Endpoint>(received->peer).port == ntohs(sender_addr.sin_port));

  CHECK(dojio::blocking::close(sender.value()).has_value());
  CHECK(dojio::blocking::close(receiver.value()).has_value());
}

TEST_CASE("blocking read/write with a fixed std::array buffer (no resize path)") {
  const std::string path = make_tmp_path("array");
  auto opened = dojio::blocking::open_at(
      path, dojio::OpenFlag::read | dojio::OpenFlag::write | dojio::OpenFlag::create | dojio::OpenFlag::truncate,
      dojio::k_default_file_mode);
  REQUIRE(opened.has_value());
  const dojio::FileDescriptor fd = opened->fd;

  std::array<std::byte, 8> out{};
  const std::string_view payload = "abcdefgh";
  std::memcpy(out.data(), payload.data(), payload.size());
  auto written = dojio::blocking::write(fd, out);
  REQUIRE(written.has_value());
  CHECK(written->size == 8);

  REQUIRE(::lseek(fd.value(), 0, SEEK_SET) == 0);
  std::array<std::byte, 8> in{};
  auto read = dojio::blocking::read(fd, in);
  REQUIRE(read.has_value());
  CHECK(read->size == 8);
  CHECK(std::string_view{reinterpret_cast<const char*>(read->buffer.data()), read->buffer.size()} == "abcdefgh");

  CHECK(dojio::blocking::close(fd).has_value());
  std::error_code error;
  std::filesystem::remove(path, error);
}

TEST_CASE("blocking bind/listen/accept/connect over loopback IPv6") {
  auto server =
      dojio::create_socket(dojio::AddressFamily::Inet6, dojio::SocketType::Stream, dojio::SocketProtocol::Tcp);
  REQUIRE(server.has_value());
  auto bound = dojio::blocking::bind(server.value(), dojio::Ipv6Endpoint::loopback(0));
  if (!bound.has_value()) {
    MESSAGE("skipping: IPv6 loopback is not available in this environment");
    return;
  }

  sockaddr_in6 addr{};
  socklen_t addr_len = sizeof(addr);
  REQUIRE(::getsockname(server->value(), reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0);
  const std::uint16_t port = ntohs(addr.sin6_port);
  REQUIRE(port != 0);
  REQUIRE(dojio::blocking::listen(server.value(), 8).has_value());

  auto client =
      dojio::create_socket(dojio::AddressFamily::Inet6, dojio::SocketType::Stream, dojio::SocketProtocol::Tcp);
  REQUIRE(client.has_value());
  REQUIRE(dojio::blocking::connect(client.value(), dojio::Ipv6Endpoint::loopback(port)).has_value());
  auto accepted = dojio::blocking::accept(server.value());
  REQUIRE(accepted.has_value());
  CHECK(accepted->fd.value() >= 0);

  CHECK(dojio::blocking::close(accepted->fd).has_value());
  CHECK(dojio::blocking::close(client.value()).has_value());
  CHECK(dojio::blocking::close(server.value()).has_value());
}

TEST_CASE("blocking close reports EBADF on an invalid descriptor") {
  auto closed = dojio::blocking::close(dojio::FileDescriptor{-1});
  REQUIRE_FALSE(closed.has_value());
  CHECK(std::get<dojio::IoError>(closed.error()).value == -EBADF);
}

#if defined(__linux__)

static_assert(std::is_same_v<decltype(dojio::blocking::opendir(std::pmr::string{})), dojio::OpenDirOp::result>);
static_assert(
    std::is_same_v<decltype(dojio::blocking::readdir(std::declval<dojio::DirHandle&>())), dojio::ReadDirOp::result>);

TEST_CASE("blocking opendir / readdir lists a directory") {
  const TempDir directory{"readdir"};
  directory.file("alpha");
  directory.file("beta");
  directory.file("nested/gamma");

  auto opened = dojio::blocking::opendir(std::pmr::string{directory.path().string()});
  REQUIRE(opened.has_value());
  dojio::DirHandle handle = std::move(opened).value();
  REQUIRE(handle.valid());

  std::vector<std::string> names;
  for (;;) {
    auto entry = dojio::blocking::readdir(handle);
    REQUIRE(entry.has_value());
    // the returned handle aliases the caller-owned handle
    CHECK(&entry->handle == &handle);
    if (!entry->item.has_value()) {
      break;
    }
    names.emplace_back(entry->item->name);
  }
  CHECK(names.size() == 3);
  CHECK(std::find(names.begin(), names.end(), "alpha") != names.end());
  CHECK(std::find(names.begin(), names.end(), "beta") != names.end());
  CHECK(std::find(names.begin(), names.end(), "nested") != names.end());
  CHECK(std::find(names.begin(), names.end(), ".") == names.end());
  CHECK(std::find(names.begin(), names.end(), "..") == names.end());

  // end of directory is idempotent
  auto again = dojio::blocking::readdir(handle);
  REQUIRE(again.has_value());
  CHECK_FALSE(again->item.has_value());
}

TEST_CASE("blocking opendir reports ENOTDIR on a regular file") {
  const TempDir directory{"opendir_error"};
  directory.file("plain");
  auto opened = dojio::blocking::opendir(std::pmr::string{(directory.path() / "plain").string()});
  REQUIRE_FALSE(opened.has_value());
  CHECK(std::get<dojio::IoError>(opened.error()).value == -ENOTDIR);
}

TEST_CASE("blocking readdir walks multiple bulks and honors include_dot_entries") {
  const TempDir directory{"readdir_bulk"};
  // a bulk_size of 1 allocates k_dirent_record_size (280) bytes, so create enough
  // entries that the directory data spans several getdents64(2) bulks
  constexpr std::int32_t k_entry_count = 40;
  for (std::int32_t index = 0; index < k_entry_count; index += 1) {
    directory.file(fmt::format("entry_{:03d}", index));
  }

  auto opened = dojio::blocking::opendir(std::pmr::string{directory.path().string()});
  REQUIRE(opened.has_value());
  dojio::DirHandle handle = std::move(opened).value();

  dojio::ReaddirOptions options{};
  options.bulk_size = 1; // one record worth of buffer: forces refetching across bulks
  options.include_dot_entries = true;
  std::vector<std::string> names;
  for (;;) {
    auto entry = dojio::blocking::readdir(handle, options);
    REQUIRE(entry.has_value());
    if (!entry->item.has_value()) {
      break;
    }
    names.emplace_back(entry->item->name);
  }
  CHECK(names.size() == static_cast<std::size_t>(k_entry_count) + 2); // + "." and ".."
  CHECK(std::find(names.begin(), names.end(), ".") != names.end());
  CHECK(std::find(names.begin(), names.end(), "..") != names.end());
  CHECK(std::find(names.begin(), names.end(), "entry_000") != names.end());
  CHECK(std::find(names.begin(), names.end(), "entry_039") != names.end());
}

TEST_CASE("blocking dirfd overloads operate relative to a directory descriptor") {
  const TempDir directory{"dirfd"};
  auto opened = dojio::blocking::opendir(std::pmr::string{directory.path().string()});
  REQUIRE(opened.has_value());
  const dojio::DirHandle dir = std::move(opened).value();

  CHECK(dojio::blocking::mkdir_at(dir.fd(), "sub").has_value());
  auto file = dojio::blocking::open_at(dir.fd(), "sub/file", dojio::OpenFlag::write | dojio::OpenFlag::create);
  REQUIRE(file.has_value());
  CHECK(dojio::blocking::close(file->fd).has_value());
  CHECK(dojio::blocking::unlink_at(dir.fd(), "sub/file").has_value());
  CHECK(dojio::blocking::rmdir_at(dir.fd(), "sub").has_value());

  auto relative = dojio::blocking::opendir(dir.fd(), std::pmr::string{"."});
  REQUIRE(relative.has_value());
  CHECK(relative->valid());
}

#endif // defined(__linux__)

TEST_CASE("blocking read/write accept char buffers and reject overflowing offsets and embedded NUL") {
  const std::string path = make_tmp_path("char_buf");
  auto opened = dojio::blocking::open_at(
      path, dojio::OpenFlag::create | dojio::OpenFlag::read | dojio::OpenFlag::write | dojio::OpenFlag::truncate,
      dojio::k_default_file_mode);
  REQUIRE(opened.has_value());
  const dojio::FileDescriptor fd = opened->fd;

  std::string payload = "hello-char";
  auto written = dojio::blocking::pwrite(fd, 0, payload);
  REQUIRE(written.has_value());
  CHECK(written->size == payload.size());

  auto read_res = dojio::blocking::pread(fd, 0, std::vector<char>(32));
  REQUIRE(read_res.has_value());
  CHECK(read_res->size == payload.size());
  CHECK(std::string(read_res->buffer.begin(), read_res->buffer.end()) == payload);

  // Offset exceeding off_t::max() returns -EINVAL
  const std::uint64_t huge_offset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) + 1ULL;
  auto bad_pread = dojio::blocking::pread(fd, huge_offset, std::vector<char>(8));
  REQUIRE_FALSE(bad_pread.has_value());
  CHECK(std::get<dojio::IoError>(bad_pread.error()).value == -EINVAL);

  // Embedded NUL in path returns -EINVAL
  std::string nul_path = path;
  nul_path.push_back('\0');
  nul_path += "extra";
  auto bad_open = dojio::blocking::open_at(nul_path, dojio::OpenFlag::read);
  REQUIRE_FALSE(bad_open.has_value());
  CHECK(std::get<dojio::IoError>(bad_open.error()).value == -EINVAL);

  CHECK(dojio::blocking::close(fd).has_value());
  std::error_code error;
  std::filesystem::remove(path, error);
}
