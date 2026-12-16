#include <doctest/doctest.h>

#include <fcntl.h>
#include <sys/socket.h>

#include <stdexcept>
#include <type_traits>

#include <dojio/composite_operations.hpp>
#include <dojio/io_flags.hpp>
#include <dojio/operations.hpp>

// The numeric mapping of the portable flag sets onto the POSIX constants is a library
// detail: this is the only test translation unit that includes <fcntl.h> for it.

namespace {

// a portable open flag set is neither a POSIX int nor convertible from one: the caller
// cannot pass an O_* constant by accident anymore
static_assert(!std::is_convertible_v<int, dojio::OpenFlag>);
static_assert(!std::is_convertible_v<dojio::OpenFlag, int>);
static_assert(std::is_convertible_v<dojio::FlagValue<dojio::OpenFlag>, dojio::OpenFlag>);

// the whole flag set stays usable in constant expressions
constexpr dojio::OpenFlag rw_trunc = dojio::OpenFlag::read | dojio::OpenFlag::write | dojio::OpenFlag::truncate;
static_assert(rw_trunc.count() == 3);
static_assert(dojio::k_directory_open_flags.test(dojio::OpenFlag::read.bit()));
static_assert(dojio::k_directory_open_flags.test(dojio::OpenFlag::directory.bit()));

} // namespace

TEST_CASE("open flags: the access mode is rebuilt from the read/write pair") {
  CHECK(dojio::detail::map_open_flag(dojio::OpenFlag{}) == (O_RDONLY | O_CLOEXEC));
  CHECK(dojio::detail::map_open_flag(dojio::OpenFlag::read) == (O_RDONLY | O_CLOEXEC));
  CHECK(dojio::detail::map_open_flag(dojio::OpenFlag::write) == (O_WRONLY | O_CLOEXEC));
  CHECK(dojio::detail::map_open_flag(dojio::OpenFlag::read | dojio::OpenFlag::write) == (O_RDWR | O_CLOEXEC));
}

TEST_CASE("open flags: close-on-exec is on by default and no_cloexec clears it") {
  const std::int32_t with_cloexec = dojio::detail::map_open_flag(dojio::OpenFlag::read);
  const std::int32_t without_cloexec =
      dojio::detail::map_open_flag(dojio::OpenFlag::read | dojio::OpenFlag::no_cloexec);
  CHECK((with_cloexec & O_CLOEXEC) != 0);
  CHECK((without_cloexec & O_CLOEXEC) == 0);
  // clearing the default close-on-exec is the only flag that removes a bit
  CHECK((with_cloexec & ~O_CLOEXEC) == without_cloexec);
}

TEST_CASE("open flags: every named flag maps onto its O_* counterpart") {
  const dojio::OpenFlag flags = dojio::OpenFlag::read | dojio::OpenFlag::write | dojio::OpenFlag::create |
                                dojio::OpenFlag::exclusive | dojio::OpenFlag::no_ctty | dojio::OpenFlag::truncate |
                                dojio::OpenFlag::append | dojio::OpenFlag::non_block | dojio::OpenFlag::dsync |
                                dojio::OpenFlag::async | dojio::OpenFlag::direct | dojio::OpenFlag::large_file |
                                dojio::OpenFlag::directory | dojio::OpenFlag::no_follow | dojio::OpenFlag::no_atime |
                                dojio::OpenFlag::path | dojio::OpenFlag::tmpfile;
  const std::int32_t posix = dojio::detail::map_open_flag(flags);
  CHECK((posix & O_RDWR) == O_RDWR);
  CHECK((posix & O_CREAT) != 0);
  CHECK((posix & O_EXCL) != 0);
  CHECK((posix & O_NOCTTY) != 0);
  CHECK((posix & O_TRUNC) != 0);
  CHECK((posix & O_APPEND) != 0);
  CHECK((posix & O_NONBLOCK) != 0);
  CHECK((posix & O_DSYNC) != 0);
  CHECK((posix & O_ASYNC) != 0);
  CHECK((posix & O_DIRECT) != 0);
  CHECK((posix & O_DIRECTORY) != 0);
  CHECK((posix & O_NOFOLLOW) != 0);
  CHECK((posix & O_NOATIME) != 0);
  CHECK((posix & O_PATH) != 0);
  CHECK((posix & O_TMPFILE) != 0);
}

TEST_CASE("open flags: non_block maps onto O_NONBLOCK") {
  CHECK(dojio::detail::map_open_flag(dojio::OpenFlag::read | dojio::OpenFlag::non_block) ==
        (O_RDONLY | O_CLOEXEC | O_NONBLOCK));
  CHECK((dojio::detail::map_open_flag(dojio::OpenFlag::read) & O_NONBLOCK) == 0);
}

TEST_CASE("open flags: sync implies dsync, like O_SYNC") {
  CHECK(dojio::detail::map_open_flag(dojio::OpenFlag::read | dojio::OpenFlag::sync) == (O_RDONLY | O_CLOEXEC | O_SYNC));
  CHECK((dojio::detail::map_open_flag(dojio::OpenFlag::read | dojio::OpenFlag::dsync) & O_DSYNC) != 0);
  CHECK((dojio::detail::map_open_flag(dojio::OpenFlag::read) & O_DSYNC) == 0);
}

TEST_CASE("open flags: the operation carries the portable set, not the POSIX int") {
  const auto op = dojio::open("/tmp/some_file", dojio::OpenFlag::read | dojio::OpenFlag::write);
  CHECK(op.flags == (dojio::OpenFlag::read | dojio::OpenFlag::write));
  CHECK(op.mode == dojio::k_default_file_mode);
  CHECK(op.mode.count() == 4);
  const auto default_op = dojio::open("/tmp/some_file");
  CHECK(default_op.flags == dojio::OpenFlag::read);
}

TEST_CASE("file mode: the permission bits map onto the S_I* constants") {
  CHECK(dojio::detail::map_file_mode(dojio::FileMode{}) == 0);
  CHECK(dojio::detail::map_file_mode(dojio::k_default_file_mode) == 0644);
  CHECK(dojio::detail::map_file_mode(dojio::k_default_directory_mode) == 0755);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::owner_read) == S_IRUSR);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::owner_write) == S_IWUSR);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::owner_exec) == S_IXUSR);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::group_read) == S_IRGRP);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::group_write) == S_IWGRP);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::group_exec) == S_IXGRP);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::other_read) == S_IROTH);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::other_write) == S_IWOTH);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::other_exec) == S_IXOTH);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::set_uid) == S_ISUID);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::set_gid) == S_ISGID);
  CHECK(dojio::detail::map_file_mode(dojio::FileMode::sticky) == S_ISVTX);
  // a mode is value typed: an integer mode cannot reach an operation by accident
  static_assert(!std::is_convertible_v<int, dojio::FileMode>);
}

TEST_CASE("file mode: the raw POSIX st_mode permission bits decode into a FileMode") {
  CHECK(dojio::detail::decode_file_mode(0) == dojio::FileMode{});
  CHECK(dojio::detail::decode_file_mode(0644) == dojio::k_default_file_mode);
  CHECK(dojio::detail::decode_file_mode(0755) == dojio::k_default_directory_mode);
  CHECK(dojio::detail::decode_file_mode(S_IRUSR) == dojio::FileMode::owner_read);
  CHECK(dojio::detail::decode_file_mode(S_IWGRP) == dojio::FileMode::group_write);
  CHECK(dojio::detail::decode_file_mode(S_IXOTH) == dojio::FileMode::other_exec);
  CHECK(dojio::detail::decode_file_mode(S_ISUID) == dojio::FileMode::set_uid);
  CHECK(dojio::detail::decode_file_mode(S_ISGID) == dojio::FileMode::set_gid);
  CHECK(dojio::detail::decode_file_mode(S_ISVTX) == dojio::FileMode::sticky);
  // the file type bits are ignored by decode_file_mode and decoded by decode_file_type
  CHECK(dojio::detail::decode_file_mode(S_IFREG | 0600) ==
        (dojio::FileMode::owner_read | dojio::FileMode::owner_write));
}

TEST_CASE("file type: the S_IFMT field decodes into the FileType selector") {
  CHECK(dojio::detail::decode_file_type(S_IFREG | 0644) == dojio::FileType::Regular);
  CHECK(dojio::detail::decode_file_type(S_IFDIR | 0755) == dojio::FileType::Directory);
  CHECK(dojio::detail::decode_file_type(S_IFLNK | 0777) == dojio::FileType::Symlink);
  CHECK(dojio::detail::decode_file_type(S_IFIFO | 0600) == dojio::FileType::Fifo);
  CHECK(dojio::detail::decode_file_type(S_IFSOCK | 0600) == dojio::FileType::Socket);
  CHECK(dojio::detail::decode_file_type(S_IFCHR | 0600) == dojio::FileType::CharDevice);
  CHECK(dojio::detail::decode_file_type(S_IFBLK | 0600) == dojio::FileType::BlockDevice);
  CHECK(dojio::detail::decode_file_type(0) == dojio::FileType::Unknown);
  CHECK(dojio::detail::decode_file_type(0644) == dojio::FileType::Unknown);
  // symmetry: the portable selector maps back onto the S_IF* bits
  CHECK(dojio::detail::map_file_type(dojio::FileType::Regular) == S_IFREG);
  CHECK(dojio::detail::map_file_type(dojio::FileType::Directory) == S_IFDIR);
  CHECK(dojio::detail::map_file_type(dojio::FileType::Symlink) == S_IFLNK);
  CHECK(dojio::detail::map_file_type(dojio::FileType::Fifo) == S_IFIFO);
  CHECK(dojio::detail::map_file_type(dojio::FileType::Socket) == S_IFSOCK);
  CHECK(dojio::detail::map_file_type(dojio::FileType::CharDevice) == S_IFCHR);
  CHECK(dojio::detail::map_file_type(dojio::FileType::BlockDevice) == S_IFBLK);
  CHECK(dojio::detail::map_file_type(dojio::FileType::Unknown) == 0);
}

TEST_CASE("Stat: the predicates and the portable fields work in a constant expression") {
  constexpr dojio::Stat regular{};
  static_assert(!regular.is_regular());
  static_assert(!regular.is_directory());
  constexpr auto directory = [] {
    dojio::Stat stat{};
    stat.type = dojio::FileType::Directory;
    stat.mode = dojio::FileMode::owner_read | dojio::FileMode::owner_exec;
    return stat;
  }();
  static_assert(directory.is_directory());
  static_assert(!directory.is_regular());
  CHECK(regular == dojio::Stat{});
  CHECK_FALSE(directory == dojio::Stat{});
}

TEST_CASE("unlink flags: remove_dir maps onto AT_REMOVEDIR") {
  CHECK(dojio::detail::map_unlink_flag(dojio::UnlinkFlag{}) == 0);
  CHECK(dojio::detail::map_unlink_flag(dojio::UnlinkFlag::remove_dir) == AT_REMOVEDIR);
  const auto op = dojio::rmdir("/tmp/some_dir");
  CHECK(op.flags == dojio::UnlinkFlag::remove_dir);
}

TEST_CASE("pipe flags: close-on-exec, non-blocking and direct I/O map onto the O_* flags") {
  CHECK(dojio::detail::map_pipe_flag(dojio::PipeFlag{}) == 0);
  CHECK(dojio::detail::map_pipe_flag(dojio::PipeFlag::cloexec) == O_CLOEXEC);
  CHECK(dojio::detail::map_pipe_flag(dojio::PipeFlag::non_block) == O_NONBLOCK);
  CHECK(dojio::detail::map_pipe_flag(dojio::PipeFlag::direct) == O_DIRECT);
  CHECK(dojio::detail::map_pipe_flag(dojio::PipeFlag::cloexec | dojio::PipeFlag::non_block) ==
        (O_CLOEXEC | O_NONBLOCK));
}

TEST_CASE("socket flags: non-block and cloexec map onto the SOCK_* flags") {
  CHECK(dojio::detail::map_socket_flag(dojio::SocketFlag{}) == 0);
  CHECK(dojio::detail::map_socket_flag(dojio::SocketFlag::non_block) == SOCK_NONBLOCK);
  CHECK(dojio::detail::map_socket_flag(dojio::SocketFlag::cloexec) == SOCK_CLOEXEC);
  CHECK(dojio::detail::map_socket_flag(dojio::SocketFlag::non_block | dojio::SocketFlag::cloexec) ==
        (SOCK_NONBLOCK | SOCK_CLOEXEC));
}

TEST_CASE("message flags: every named flag maps onto its MSG_* counterpart") {
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag{}) == 0);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::oob) == MSG_OOB);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::peek) == MSG_PEEK);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::dont_route) == MSG_DONTROUTE);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::wait_all) == MSG_WAITALL);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::dont_wait) == MSG_DONTWAIT);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::more) == MSG_MORE);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::no_signal) == MSG_NOSIGNAL);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::err_queue) == MSG_ERRQUEUE);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::confirm) == MSG_CONFIRM);
  CHECK(dojio::detail::map_message_flag(dojio::MessageFlag::zero_copy) == MSG_ZEROCOPY);
  CHECK((dojio::detail::map_message_flag(dojio::MessageFlag::wait_all | dojio::MessageFlag::no_signal) & MSG_WAITALL) !=
        0);
}

TEST_CASE("open flags: a directory open is read only with the default close-on-exec") {
  CHECK(dojio::detail::map_open_flag(dojio::k_directory_open_flags) == (O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  // the mkdir-recursive directory check resolves the entry without opening it for I/O
  CHECK((dojio::detail::map_open_flag(dojio::detail::k_mkdir_recursive_dir_check_flags) & O_PATH) != 0);
  CHECK((dojio::detail::map_open_flag(dojio::detail::k_mkdir_recursive_dir_check_flags) & O_DIRECTORY) != 0);
}

TEST_CASE("flag mappers reject unnamed in-range bits") {
  dojio::FileMode file_mode{};
  file_mode.set(12);
  CHECK_THROWS_AS(static_cast<void>(dojio::detail::map_file_mode(file_mode)), std::logic_error);

  dojio::OpenFlag open_flag{};
  open_flag.set(19);
  CHECK_THROWS_AS(static_cast<void>(dojio::detail::map_open_flag(open_flag)), std::logic_error);

  dojio::UnlinkFlag unlink_flag{};
  unlink_flag.set(1);
  CHECK_THROWS_AS(static_cast<void>(dojio::detail::map_unlink_flag(unlink_flag)), std::logic_error);

  dojio::PipeFlag pipe_flag{};
  pipe_flag.set(3);
  CHECK_THROWS_AS(static_cast<void>(dojio::detail::map_pipe_flag(pipe_flag)), std::logic_error);

  dojio::SocketFlag socket_flag{};
  socket_flag.set(2);
  CHECK_THROWS_AS(static_cast<void>(dojio::detail::map_socket_flag(socket_flag)), std::logic_error);

  dojio::MessageFlag message_flag{};
  message_flag.set(10);
  CHECK_THROWS_AS(static_cast<void>(dojio::detail::map_message_flag(message_flag)), std::logic_error);
}
