#include <doctest/doctest.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fmt/format.h>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <dojio/result.hpp>
#include <dojio/ring_engine.hpp>

namespace {

std::string make_tmp_path(const std::string& tag) {
  static std::int32_t counter = 0;
  counter += 1;
  return (std::filesystem::temp_directory_path() / fmt::format("dojio_test_{}_{}_{}", tag, ::getpid(), counter))
      .string();
}

std::string make_tmp_file(const std::string& tag, std::string_view content) {
  const std::string path = make_tmp_path(tag);
  const std::int32_t fd = static_cast<std::int32_t>(::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644));
  REQUIRE(fd >= 0);
  REQUIRE(::write(fd, content.data(), static_cast<std::size_t>(content.size())) ==
          static_cast<::ssize_t>(content.size()));
  ::close(fd);
  return path;
}

std::vector<std::byte> to_bytes(std::string_view s) {
  return {reinterpret_cast<const std::byte*>(s.data()), reinterpret_cast<const std::byte*>(s.data()) + s.size()};
}

std::string to_string(const std::vector<std::byte>& b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }

} // namespace

TEST_CASE("open, write, pwrite, pread, read, fstat, close on a file") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    CHECK(engine->sqpoll_enabled() == sqpoll);
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    // "hello world dojio!" = 18 bytes
    const std::string path = make_tmp_file("file_ops", "hello world dojio!");

    // open
    dojio::FileDescriptor fd{-1};
    engine->submit(dojio::open_at(path, dojio::OpenFlag::read | dojio::OpenFlag::write),
                   [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                     REQUIRE(r.has_value());
                     fd = r->fd;
                   });
    engine->process(Mode::Batch);
    REQUIRE(fd.value() >= 0);

    // write at the current position (0): overwrite the first 4 bytes with "ABCD"
    std::uint64_t written = 0;
    engine->submit(dojio::write(fd, to_bytes("ABCD")),
                   [&](dojio::RingEngine&, dojio::Result<dojio::WriteResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     written = r->size;
                   });
    engine->process(Mode::Batch);
    CHECK(written == 4);

    // pwrite at offset 8: "WXYZ" (does not move the current position)
    std::uint64_t pwritten = 0;
    engine->submit(dojio::pwrite(fd, 8, to_bytes("WXYZ")),
                   [&](dojio::RingEngine&, dojio::Result<dojio::PwriteResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     pwritten = r->size;
                     CHECK(r->offset == 8);
                   });
    engine->process(Mode::Batch);
    CHECK(pwritten == 4);
    // file is now "ABCDo woWXYZdojio!"

    // pread 8 bytes at offset 0
    std::string pread_out;
    engine->submit(dojio::pread(fd, 0, std::vector<std::byte>(8)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::PreadResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     CHECK(r->size == 8);
                     CHECK(r->buffer.size() == 8); // buffer shrunk to the bytes read
                     pread_out = to_string(r->buffer);
                   });
    engine->process(Mode::Batch);
    CHECK(pread_out == "ABCDo wo");

    // read at the current position (4 after the write): 6 bytes
    std::string read_out;
    engine->submit(dojio::read(fd, std::vector<std::byte>(6)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::ReadResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     CHECK(r->size == 6);
                     read_out = to_string(r->buffer);
                   });
    engine->process(Mode::Batch);
    CHECK(read_out == "o woWX");

    // fstat: the result is the struct stat built from the kernel-filled statx buffer
    engine->submit(dojio::fstat(fd), [&](dojio::RingEngine&, dojio::Result<dojio::Stat> r) {
      REQUIRE(r.has_value());
      CHECK(r->size == 18);
      CHECK(r->is_regular());
    });
    engine->process(Mode::Batch);

    // close
    bool closed = false;
    engine->submit(dojio::close(fd), [&](dojio::RingEngine&, dojio::Result<dojio::CloseResult> r) {
      REQUIRE(r.has_value());
      CHECK(r->fd == fd);
      closed = true;
    });
    engine->process(Mode::Batch);
    CHECK(closed);

    // open, write, pwrite, pread, read, fstat, close
    CHECK(engine->count_operations(State::Completed) == 7);
    CHECK(engine->count_operations(State::Failed) == 0);
    CHECK(engine->count_operations(State::Pending) == 0);
    ::unlink(path.c_str());
  }
}

TEST_CASE("pread into a std::array buffer") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    CHECK(engine->sqpoll_enabled() == sqpoll);
    using Mode = dojio::RingEngine::ProcessMode;
    const std::string path = make_tmp_file("array_buf", "0123456789");
    dojio::FileDescriptor fd{-1};
    engine->submit(dojio::open_at(path, dojio::OpenFlag::read),
                   [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                     REQUIRE(r.has_value());
                     fd = r->fd;
                   });
    engine->process(Mode::Batch);
    REQUIRE(fd.value() >= 0);

    std::array<std::byte, 4> buf{};
    engine->submit(dojio::pread(fd, 6, std::move(buf)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::PreadResult<std::array<std::byte, 4>>> r) {
                     REQUIRE(r.has_value());
                     CHECK(r->size == 4);
                     const auto& b = r->buffer;
                     CHECK(std::string{reinterpret_cast<const char*>(b.data()), b.size()} == "6789");
                   });
    engine->process(Mode::Batch);
    engine->submit(dojio::close(fd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->process(Mode::Batch);
    ::unlink(path.c_str());
  }
}

TEST_CASE("open of a missing file fails with the mapped I/O code") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    CHECK(engine->sqpoll_enabled() == sqpoll);
    using State = dojio::RingEngine::OperationState;
    bool called = false;
    engine->submit(dojio::open_at("/tmp/dojio_definitely_missing_file_xyz", dojio::OpenFlag::read),
                   [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                     called = true;
                     CHECK_FALSE(r.has_value());
                     REQUIRE(std::holds_alternative<dojio::IoError>(r.error()));
                     CHECK(std::get<dojio::IoError>(r.error()).value == -ENOENT);
                   });
    engine->process(dojio::RingEngine::ProcessMode::Batch);
    CHECK(called);
    CHECK(engine->count_operations(State::Failed) == 1);
    CHECK(engine->count_operations(State::Completed) == 0);
  }
}

TEST_CASE("read on a closed fd fails with EBADF") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    CHECK(engine->sqpoll_enabled() == sqpoll);
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string path = make_tmp_file("ebadf", "data");
    dojio::FileDescriptor fd{-1};
    engine->submit(dojio::open_at(path, dojio::OpenFlag::read),
                   [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                     REQUIRE(r.has_value());
                     fd = r->fd;
                   });
    engine->process(Mode::Batch);
    engine->submit(dojio::close(fd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->process(Mode::Batch);

    bool called = false;
    engine->submit(dojio::pread(fd, 0, std::vector<std::byte>(4)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::PreadResult<std::vector<std::byte>>> r) {
                     called = true;
                     CHECK_FALSE(r.has_value());
                     REQUIRE(std::holds_alternative<dojio::IoError>(r.error()));
                     CHECK(std::get<dojio::IoError>(r.error()).value == -EBADF);
                   });
    engine->process(Mode::Batch);
    CHECK(called);
    CHECK(engine->count_operations(State::Failed) == 1);
    ::unlink(path.c_str());
  }
}

TEST_CASE("ftruncate shrinks and grows a file") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    CHECK(engine->sqpoll_enabled() == sqpoll);
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string path = make_tmp_file("ftruncate", "0123456789"); // 10 bytes

    dojio::FileDescriptor fd{-1};
    engine->submit(dojio::open_at(path, dojio::OpenFlag::read | dojio::OpenFlag::write),
                   [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                     REQUIRE(r.has_value());
                     fd = r->fd;
                   });
    engine->process(Mode::Batch);
    REQUIRE(fd.value() >= 0);

    // shrink the file to 4 bytes
    bool truncated = false;
    engine->submit(dojio::ftruncate(fd, 4), [&](dojio::RingEngine&, dojio::Result<dojio::FtruncateResult> r) {
      REQUIRE(r.has_value());
      CHECK(r->length == 4);
      truncated = true;
    });
    engine->process(Mode::Batch);
    CHECK(truncated);

    // the file is now exactly 4 bytes long
    engine->submit(dojio::fstat(fd), [&](dojio::RingEngine&, dojio::Result<dojio::Stat> r) {
      REQUIRE(r.has_value());
      CHECK(r->size == 4);
    });
    engine->process(Mode::Batch);

    // reading past the end returns the 4 remaining bytes
    std::string shrunk;
    engine->submit(dojio::pread(fd, 0, std::vector<std::byte>(8)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::PreadResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     CHECK(r->size == 4);
                     shrunk = to_string(r->buffer);
                   });
    engine->process(Mode::Batch);
    CHECK(shrunk == "0123");

    // grow the file back to 12 bytes: the new bytes read as zeroes
    engine->submit(dojio::ftruncate(fd, 12), [&](dojio::RingEngine&, dojio::Result<dojio::FtruncateResult> r) {
      REQUIRE(r.has_value());
      CHECK(r->length == 12);
    });
    engine->process(Mode::Batch);
    engine->submit(dojio::fstat(fd), [&](dojio::RingEngine&, dojio::Result<dojio::Stat> r) {
      REQUIRE(r.has_value());
      CHECK(r->size == 12);
    });
    engine->process(Mode::Batch);
    std::string grown;
    engine->submit(dojio::pread(fd, 4, std::vector<std::byte>(8)),
                   [&](dojio::RingEngine&, dojio::Result<dojio::PreadResult<std::vector<std::byte>>> r) {
                     REQUIRE(r.has_value());
                     CHECK(r->size == 8);
                     grown = to_string(r->buffer);
                   });
    engine->process(Mode::Batch);
    CHECK(grown == std::string(8, '\0'));

    engine->submit(dojio::close(fd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->process(Mode::Batch);
    CHECK(engine->count_operations(State::Failed) == 0);
    ::unlink(path.c_str());
  }
}

TEST_CASE("mkdir_at creates a directory and reports EEXIST when it already exists") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string dir = make_tmp_path("mkdir_at");

    bool created = false;
    engine->submit(dojio::mkdir_at(dir), [&](dojio::RingEngine&, dojio::Result<void> r) {
      CHECK(r.has_value());
      created = true;
    });
    engine->process(Mode::Batch);
    CHECK(created);

    // the directory really exists on the filesystem
    struct stat st {};
    REQUIRE(::stat(dir.c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));

    // creating it a second time fails with the mapped I/O code
    bool failed = false;
    engine->submit(dojio::mkdir_at(dir), [&](dojio::RingEngine&, dojio::Result<void> r) {
      failed = true;
      CHECK_FALSE(r.has_value());
      REQUIRE(std::holds_alternative<dojio::IoError>(r.error()));
      CHECK(std::get<dojio::IoError>(r.error()).value == -EEXIST);
    });
    engine->process(Mode::Batch);
    CHECK(failed);
    CHECK(engine->count_operations(State::Completed) == 1);
    CHECK(engine->count_operations(State::Failed) == 1);
    CHECK(engine->count_operations(State::Pending) == 0);

    ::rmdir(dir.c_str());
  }
}

TEST_CASE("mkdir_at creates a directory relative to a dirfd") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    const std::string base = make_tmp_path("mkdir_at_dirfd");
    REQUIRE(::mkdir(base.c_str(), 0755) == 0);

    dojio::FileDescriptor dirfd{-1};
    engine->submit(dojio::open_at(base, dojio::OpenFlag::read),
                   [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                     REQUIRE(r.has_value());
                     dirfd = r->fd;
                   });
    engine->process(Mode::Batch);
    REQUIRE(dirfd.value() >= 0);

    bool created = false;
    engine->submit(
        dojio::mkdir_at(dirfd, "child",
                        dojio::FileMode::owner_read | dojio::FileMode::owner_write | dojio::FileMode::owner_exec),
        [&](dojio::RingEngine&, dojio::Result<void> r) {
          CHECK(r.has_value());
          created = true;
        });
    engine->process(Mode::Batch);
    CHECK(created);

    struct stat st {};
    REQUIRE(::stat((base + "/child").c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));

    engine->submit(dojio::close(dirfd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->process(Mode::Batch);
    ::rmdir((base + "/child").c_str());
    ::rmdir(base.c_str());
  }
}

TEST_CASE("unlink_at removes a file and reports ENOENT when it is already gone") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string path = make_tmp_file("unlink_at", "payload");

    bool removed = false;
    engine->submit(dojio::unlink_at(path), [&](dojio::RingEngine&, dojio::Result<void> r) {
      CHECK(r.has_value());
      removed = true;
    });
    engine->process(Mode::Batch);
    CHECK(removed);

    struct stat st {};
    CHECK(::stat(path.c_str(), &st) != 0);

    // removing it a second time fails with the mapped I/O code
    bool failed = false;
    engine->submit(dojio::unlink_at(path), [&](dojio::RingEngine&, dojio::Result<void> r) {
      failed = true;
      CHECK_FALSE(r.has_value());
      REQUIRE(std::holds_alternative<dojio::IoError>(r.error()));
      CHECK(std::get<dojio::IoError>(r.error()).value == -ENOENT);
    });
    engine->process(Mode::Batch);
    CHECK(failed);
    CHECK(engine->count_operations(State::Completed) == 1);
    CHECK(engine->count_operations(State::Failed) == 1);
    CHECK(engine->count_operations(State::Pending) == 0);
  }
}

TEST_CASE("rmdir_at removes an empty directory and refuses a non-empty one") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;

    // rmdir_at removes an empty directory
    const std::string dir = make_tmp_path("rmdir_at");
    REQUIRE(::mkdir(dir.c_str(), 0755) == 0);
    bool dir_removed = false;
    engine->submit(dojio::rmdir_at(dir), [&](dojio::RingEngine&, dojio::Result<void> r) {
      CHECK(r.has_value());
      dir_removed = true;
    });
    engine->process(Mode::Batch);
    CHECK(dir_removed);
    struct stat st {};
    CHECK(::stat(dir.c_str(), &st) != 0);

    // rmdir_at on a non-empty directory fails with the mapped I/O code
    const std::string parent = make_tmp_path("rmdir_at_nonempty");
    REQUIRE(::mkdir(parent.c_str(), 0755) == 0);
    const std::string child = parent + "/child";
    REQUIRE(::mkdir(child.c_str(), 0755) == 0);
    bool not_empty = false;
    engine->submit(dojio::rmdir_at(parent), [&](dojio::RingEngine&, dojio::Result<void> r) {
      not_empty = true;
      CHECK_FALSE(r.has_value());
      REQUIRE(std::holds_alternative<dojio::IoError>(r.error()));
      CHECK(std::get<dojio::IoError>(r.error()).value == -ENOTEMPTY);
    });
    engine->process(Mode::Batch);
    CHECK(not_empty);

    // plain unlink_at refuses to remove a directory (no AT_REMOVEDIR)
    bool is_dir = false;
    engine->submit(dojio::unlink_at(parent), [&](dojio::RingEngine&, dojio::Result<void> r) {
      is_dir = true;
      CHECK_FALSE(r.has_value());
      REQUIRE(std::holds_alternative<dojio::IoError>(r.error()));
      CHECK(std::get<dojio::IoError>(r.error()).value == -EISDIR);
    });
    engine->process(Mode::Batch);
    CHECK(is_dir);
    CHECK(engine->count_operations(State::Failed) == 2);

    ::rmdir(child.c_str());
    ::rmdir(parent.c_str());
  }
}

TEST_CASE("unlink_at and rmdir_at operate relative to a dirfd") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    if (!ring_engine_result.has_value()) {
      // SQPOLL is not available on this kernel / without the required privileges:
      // the setup failure is reported as an IoUringSetup error; skip the
      // sqpoll=true iteration instead of failing
      CHECK(ring_engine_result.error().opcode == dojio::ErrorOpcode::IoUringSetup);
      continue;
    }
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    const std::string base = make_tmp_path("unlink_at_dirfd");
    REQUIRE(::mkdir(base.c_str(), 0755) == 0);
    const std::string file = base + "/file";
    const std::int32_t raw = ::open(file.c_str(), O_CREAT | O_RDWR, 0644);
    REQUIRE(raw >= 0);
    ::close(raw);
    const std::string sub = base + "/sub";
    REQUIRE(::mkdir(sub.c_str(), 0755) == 0);

    dojio::FileDescriptor dirfd{-1};
    engine->submit(dojio::open_at(base, dojio::OpenFlag::read),
                   [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                     REQUIRE(r.has_value());
                     dirfd = r->fd;
                   });
    engine->process(Mode::Batch);
    REQUIRE(dirfd.value() >= 0);

    bool unlinked = false;
    engine->submit(dojio::unlink_at(dirfd, "file"), [&](dojio::RingEngine&, dojio::Result<void> r) {
      CHECK(r.has_value());
      unlinked = true;
    });
    engine->process(Mode::Batch);
    CHECK(unlinked);
    CHECK(::access(file.c_str(), F_OK) != 0);

    bool dir_removed = false;
    engine->submit(dojio::rmdir_at(dirfd, "sub"), [&](dojio::RingEngine&, dojio::Result<void> r) {
      CHECK(r.has_value());
      dir_removed = true;
    });
    engine->process(Mode::Batch);
    CHECK(dir_removed);
    CHECK(::access(sub.c_str(), F_OK) != 0);

    engine->submit(dojio::close(dirfd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->process(Mode::Batch);
    ::rmdir(base.c_str());
  }
}
