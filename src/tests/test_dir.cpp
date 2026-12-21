#include <doctest/doctest.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <limits>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <dojio/dir.hpp>
#include <dojio/ring_engine.hpp>

namespace {

using Mode = dojio::RingEngine::ProcessMode;

std::pmr::string to_pmr(std::string_view text, std::pmr::memory_resource* resource) {
  return std::pmr::string(text.data(), text.size(), resource);
}

/// Creates a unique temporary directory, removed on destruction.
class TempDir {
public:
  explicit TempDir(std::string_view tag) {
    static std::int32_t counter = 0;
    counter += 1;
    path_ = std::filesystem::temp_directory_path() / fmt::format("dojio_dir_{}_{}_{}", tag, ::getpid(), counter);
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
    std::ofstream stream(full);
    stream << "x";
  }

  void directory(std::string_view name) const { std::filesystem::create_directories(path_ / name); }

private:
  std::filesystem::path path_;
};

std::unique_ptr<dojio::RingEngine> make_engine(bool sqpoll = false) {
  auto result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
  REQUIRE(result.has_value());
  return std::move(result).value();
}

dojio::DirHandle open_dir(dojio::RingEngine& engine, const std::filesystem::path& path,
                          std::pmr::memory_resource* resource) {
  dojio::DirHandle handle;
  engine.submit(dojio::opendir(to_pmr(path.string(), resource)),
                [&](dojio::RingEngine&, dojio::OpenDirOp::result result) {
                  REQUIRE(result.has_value());
                  handle = std::move(result).value();
                });
  engine.process(Mode::Batch);
  CHECK(handle.valid());
  return handle;
}

/// Lists a directory through readdir and returns the entry names (dot entries are
/// filtered by readdir by default).
std::vector<std::string> list_dir(dojio::RingEngine& engine, dojio::DirHandle handle, dojio::ReaddirOptions options,
                                  std::pmr::memory_resource* resource) {
  std::vector<std::string> names;
  bool saw_done = false;
  engine.submit(dojio::readdir(std::move(handle), options, resource),
                [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                  REQUIRE(result.has_value());
                  if (!result->item.has_value()) {
                    saw_done = true;
                    return dojio::OperationAction::Stop;
                  }
                  names.emplace_back(result->item->name);
                  return dojio::OperationAction::Continue;
                });
  engine.process(Mode::Batch);
  CHECK(saw_done);
  return names;
}

} // namespace

TEST_CASE("opendir and readdir operation objects expose the expected fields") {
  auto resource = std::pmr::new_delete_resource();
  auto op = dojio::opendir(to_pmr("/tmp/some_directory", resource));
  CHECK(op.parent == dojio::FileDescriptor{dojio::k_at_fdcwd});
  CHECK(op.path == "/tmp/some_directory");
  CHECK((op.flags & dojio::OpenFlag::directory).any());
  CHECK((op.flags & dojio::OpenFlag::no_cloexec).none());

  const dojio::FileDescriptor parent{7};
  auto relative = dojio::opendir(parent, to_pmr("child", resource));
  CHECK(relative.parent == parent);
  CHECK(relative.path == "child");

  dojio::ReaddirOptions options;
  CHECK(options.bulk_size == 64);
  CHECK(options.include_dot_entries == false);
  options.bulk_size = 8;
  auto read = dojio::readdir(dojio::DirHandle{dojio::FileDescriptor{3}}, options, resource);
  CHECK(read.options.bulk_size == 8);
  CHECK(read.resource == resource);
  CHECK(read.handle.fd() == dojio::FileDescriptor{3});

  static_assert(std::is_same_v<dojio::OpenDirOp::result_value, dojio::DirHandle>);
  static_assert(std::is_same_v<dojio::ReadDirOp::result_value, dojio::ReaddirEntry>);
  static_assert(!std::is_copy_constructible_v<dojio::DirHandle>);
  static_assert(std::is_move_constructible_v<dojio::DirHandle>);
}

TEST_CASE("DirHandle is move-only and owns its descriptor") {
  const std::int32_t fd = static_cast<std::int32_t>(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  REQUIRE(fd >= 0);
  dojio::DirHandle handle{dojio::FileDescriptor{fd}};
  CHECK(handle.valid());
  CHECK(handle.fd() == dojio::FileDescriptor{fd});

  dojio::DirHandle moved = std::move(handle);
  CHECK_FALSE(handle.valid());
  CHECK(moved.valid());
  CHECK(moved.fd() == dojio::FileDescriptor{fd});
  // moved closes fd on destruction; verify it is gone
  const std::int32_t owned = moved.fd().value();
  moved = dojio::DirHandle{};
  CHECK(::close(owned) == -1);
  CHECK(errno == EBADF);
}

TEST_CASE("opendir reports an error for a missing directory") {
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  bool failed = false;
  engine->submit(dojio::opendir(to_pmr("/dojio/definitely/missing/directory", resource)),
                 [&](dojio::RingEngine&, dojio::OpenDirOp::result result) {
                   REQUIRE_FALSE(result.has_value());
                   CHECK(std::holds_alternative<dojio::IoError>(result.error()));
                   failed = true;
                 });
  engine->process(Mode::Batch);
  CHECK(failed);
}

TEST_CASE("opendir reports an error for a regular file") {
  TempDir dir("opendir_file");
  dir.file("plain.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  bool failed = false;
  engine->submit(dojio::opendir(to_pmr((dir.path() / "plain.txt").string(), resource)),
                 [&](dojio::RingEngine&, dojio::OpenDirOp::result result) {
                   REQUIRE_FALSE(result.has_value());
                   failed = true;
                 });
  engine->process(Mode::Batch);
  CHECK(failed);
}

TEST_CASE("readdir lists every entry of a directory") {
  TempDir dir("list");
  dir.file("alpha.txt");
  dir.file("beta.txt");
  dir.file("gamma.txt");
  dir.directory("subdir");
  dir.file("subdir/nested.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  for (const std::uint64_t bulk : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{64}}) {
    CAPTURE(bulk);
    dojio::ReaddirOptions options;
    options.bulk_size = bulk;
    std::vector<std::string> names = list_dir(*engine, open_dir(*engine, dir.path(), resource), options, resource);
    std::sort(names.begin(), names.end());
    const std::vector<std::string> expected{"alpha.txt", "beta.txt", "gamma.txt", "subdir"};
    CHECK(names == expected);
  }
}

TEST_CASE("readdir returns an empty listing for an empty directory") {
  TempDir dir("empty");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  const std::vector<std::string> names = list_dir(*engine, open_dir(*engine, dir.path(), resource), {}, resource);
  CHECK(names.empty());
}

TEST_CASE("readdir filters dot entries by default and can include them") {
  TempDir dir("dots");
  dir.file("one.txt");
  dir.file("two.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  std::vector<std::string> filtered = list_dir(*engine, open_dir(*engine, dir.path(), resource), {}, resource);
  CHECK(std::find(filtered.begin(), filtered.end(), ".") == filtered.end());
  CHECK(std::find(filtered.begin(), filtered.end(), "..") == filtered.end());
  std::sort(filtered.begin(), filtered.end());
  CHECK(filtered == std::vector<std::string>{"one.txt", "two.txt"});

  dojio::ReaddirOptions options;
  options.include_dot_entries = true;
  std::vector<std::string> all = list_dir(*engine, open_dir(*engine, dir.path(), resource), options, resource);
  CHECK(std::find(all.begin(), all.end(), ".") != all.end());
  CHECK(std::find(all.begin(), all.end(), "..") != all.end());
}

TEST_CASE("readdir reports the entry types") {
  TempDir dir("types");
  dir.file("regular.txt");
  dir.directory("a_directory");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  bool saw_regular = false;
  bool saw_directory = false;
  engine->submit(dojio::readdir(open_dir(*engine, dir.path(), resource), {}, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (const auto& entry = result->item) {
                     if (entry->name == "regular.txt") {
                       saw_regular = entry->type == dojio::FileType::Regular;
                     }
                     if (entry->name == "a_directory") {
                       saw_directory = entry->type == dojio::FileType::Directory;
                     }
                     return dojio::OperationAction::Continue;
                   }
                   return dojio::OperationAction::Stop;
                 });
  engine->process(Mode::Batch);
  CHECK(saw_regular);
  CHECK(saw_directory);
}

TEST_CASE("readdir on a regular file reports an error") {
  TempDir dir("readdir_file");
  dir.file("plain.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  const std::int32_t fd = static_cast<std::int32_t>(::open((dir.path() / "plain.txt").c_str(), O_RDONLY | O_CLOEXEC));
  REQUIRE(fd >= 0);

  bool failed = false;
  engine->submit(dojio::readdir(dojio::DirHandle{dojio::FileDescriptor{fd}}, {}, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE_FALSE(result.has_value());
                   failed = true;
                   return dojio::OperationAction::Stop;
                 });
  engine->process(Mode::Batch);
  CHECK(failed);
}

TEST_CASE("readdir can pause mid-bulk by moving the handle out and resume later") {
  TempDir dir("pause");
  constexpr std::int32_t count = 12;
  for (std::int32_t i = 0; i < count; i++) {
    dir.file(fmt::format("entry_{:03d}.txt", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirOptions options;
  options.bulk_size = 64; // all entries fit in a single bulk

  std::vector<std::string> first;
  dojio::DirHandle paused;
  engine->submit(dojio::readdir(open_dir(*engine, dir.path(), resource), options, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (const auto& entry = result->item) {
                     first.emplace_back(entry->name);
                     if (first.size() == 3) {
                       paused = std::move(result->handle);
                       return dojio::OperationAction::Stop;
                     }
                     return dojio::OperationAction::Continue;
                   }
                   return dojio::OperationAction::Continue;
                 });
  engine->process(Mode::Batch);
  REQUIRE(first.size() == 3);
  REQUIRE(paused.valid());

  std::vector<std::string> rest;
  bool saw_done = false;
  engine->submit(dojio::readdir(std::move(paused), options, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (!result->item.has_value()) {
                     saw_done = true;
                     return dojio::OperationAction::Stop;
                   }
                   rest.emplace_back(result->item->name);
                   return dojio::OperationAction::Continue;
                 });
  engine->process(Mode::Batch);
  CHECK(saw_done);
  // resuming restarts on the entry that was interrupted, not on the next one
  REQUIRE(!rest.empty());
  CHECK(rest.front() == first.back());

  std::vector<std::string> all = first;
  all.insert(all.end(), rest.begin() + 1, rest.end());
  std::sort(all.begin(), all.end());
  CHECK(all.size() == static_cast<std::size_t>(count));
  CHECK(std::adjacent_find(all.begin(), all.end()) == all.end());
  for (std::int32_t i = 0; i < count; i++) {
    CHECK(std::find(all.begin(), all.end(), fmt::format("entry_{:03d}.txt", i)) != all.end());
  }
}

TEST_CASE("readdir resumes on the interrupted entry, not on the next one") {
  TempDir dir("interrupt_entry");
  constexpr std::int32_t count = 6;
  for (std::int32_t i = 0; i < count; i++) {
    dir.file(fmt::format("i{}.txt", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  // exercise the interruption both inside a bulk and on a bulk boundary (bulk_size
  // 1 makes every entry its own bulk)
  for (const std::uint64_t bulk : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{64}}) {
    CAPTURE(bulk);
    dojio::ReaddirOptions options;
    options.bulk_size = bulk;

    std::string interrupted;
    dojio::DirHandle paused;
    std::vector<std::string> before;
    engine->submit(dojio::readdir(open_dir(*engine, dir.path(), resource), options, resource),
                   [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                     REQUIRE(result.has_value());
                     REQUIRE(result->item.has_value());
                     interrupted = std::string(result->item->name);
                     before.emplace_back(interrupted);
                     if (before.size() == 3) {
                       paused = std::move(result->handle);
                       return dojio::OperationAction::Stop;
                     }
                     return dojio::OperationAction::Continue;
                   });
    engine->process(Mode::Batch);
    REQUIRE(paused.valid());
    REQUIRE(before.size() == 3);

    std::vector<std::string> after;
    engine->submit(dojio::readdir(std::move(paused), options, resource),
                   [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                     REQUIRE(result.has_value());
                     if (!result->item.has_value()) {
                       return dojio::OperationAction::Stop;
                     }
                     after.emplace_back(result->item->name);
                     return dojio::OperationAction::Continue;
                   });
    engine->process(Mode::Batch);

    // the interrupted entry is the first one delivered again, then the listing continues
    REQUIRE(!after.empty());
    CHECK(after.front() == interrupted);
    CHECK(after.front() == before.back());
    CHECK(after.size() == static_cast<std::size_t>(count) - before.size() + 1);
  }
}

TEST_CASE("readdir resumes across several small bulks") {
  TempDir dir("resume_bulk");
  constexpr std::int32_t count = 20;
  for (std::int32_t i = 0; i < count; i++) {
    dir.file(fmt::format("f{:03d}", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirOptions options;
  options.bulk_size = 1; // one entry per getdents64 call

  std::vector<std::string> names;
  engine->submit(dojio::readdir(open_dir(*engine, dir.path(), resource), options, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (const auto& entry = result->item) {
                     names.emplace_back(entry->name);
                   }
                   return dojio::OperationAction::Continue;
                 });
  engine->process(Mode::Batch);
  CHECK(names.size() == static_cast<std::size_t>(count));
  std::sort(names.begin(), names.end());
  CHECK(std::adjacent_find(names.begin(), names.end()) == names.end());
}

TEST_CASE("readdir interleaves with other operations on the same engine") {
  TempDir dir("interleave");
  for (std::int32_t i = 0; i < 8; i++) {
    dir.file(fmt::format("file_{}.txt", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  auto handle = open_dir(*engine, dir.path(), resource);
  std::vector<std::string> names;
  engine->submit(dojio::readdir(std::move(handle), {}, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (const auto& entry = result->item) {
                     names.emplace_back(entry->name);
                   }
                   return dojio::OperationAction::Continue;
                 });

  // a few unrelated operations progress alongside the listing
  std::int32_t opened = 0;
  for (std::int32_t i = 0; i < 3; i++) {
    engine->submit(dojio::open((dir.path() / "file_0.txt").string(), dojio::OpenFlag::read),
                   [&](dojio::RingEngine& ring, dojio::Result<dojio::OpenAtResult> result) {
                     REQUIRE(result.has_value());
                     opened += 1;
                     ring.submit(dojio::close(result->fd),
                                 [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
                   });
  }
  engine->process(Mode::Batch);
  CHECK(opened == 3);
  CHECK(names.size() == 8);
}

TEST_CASE("readdir finishes and the engine becomes idle") {
  TempDir dir("idle");
  dir.file("a");
  dir.file("b");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  const std::uint64_t before = engine->count_operations(dojio::RingEngine::OperationState::Pending);
  engine->submit(dojio::readdir(open_dir(*engine, dir.path(), resource), {}, resource),
                 [](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   return dojio::OperationAction::Continue;
                 });
  engine->process(Mode::Batch);
  CHECK(engine->count_operations(dojio::RingEngine::OperationState::Pending) == before);
}

TEST_CASE("opendir with a parent descriptor and a relative name") {
  TempDir dir("relative");
  dir.file("child/inside.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::DirHandle parent = open_dir(*engine, dir.path(), resource);

  dojio::DirHandle child;
  engine->submit(dojio::opendir(parent.fd(), to_pmr("child", resource)),
                 [&](dojio::RingEngine&, dojio::OpenDirOp::result result) {
                   REQUIRE(result.has_value());
                   child = std::move(result).value();
                 });
  engine->process(Mode::Batch);
  REQUIRE(child.valid());

  const std::vector<std::string> names = list_dir(*engine, std::move(child), {}, resource);
  CHECK(names == std::vector<std::string>{"inside.txt"});
}

TEST_CASE("opendir and readdir work with SQPOLL enabled") {
  for (const bool sqpoll : {false, true}) {
    CAPTURE(sqpoll);
    TempDir dir("sqpoll");
    dir.file("x.txt");
    dir.file("y.txt");
    auto resource = std::pmr::new_delete_resource();
    auto engine = make_engine(sqpoll);
    std::vector<std::string> names = list_dir(*engine, open_dir(*engine, dir.path(), resource), {}, resource);
    std::sort(names.begin(), names.end());
    CHECK(names == std::vector<std::string>{"x.txt", "y.txt"});
  }
}

TEST_CASE("readdir is driven by non-blocking polling") {
  TempDir dir("poll");
  constexpr std::int32_t count = 5;
  for (std::int32_t i = 0; i < count; i++) {
    dir.file(fmt::format("f{}.txt", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  std::vector<std::string> names;
  bool done = false;
  engine->submit(dojio::readdir(open_dir(*engine, dir.path(), resource), {}, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (!result->item.has_value()) {
                     done = true;
                     return dojio::OperationAction::Stop;
                   }
                   names.emplace_back(result->item->name);
                   return dojio::OperationAction::Continue;
                 });
  for (std::int32_t i = 0; i < 1000 && !done; i++) {
    engine->poll();
  }
  CHECK(done);
  CHECK(names.size() == static_cast<std::size_t>(count));
}

TEST_CASE("moving the handle out and returning Continue also pauses the listing") {
  TempDir dir("pause_continue");
  constexpr std::int32_t count = 6;
  for (std::int32_t i = 0; i < count; i++) {
    dir.file(fmt::format("p{}.txt", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirOptions options;
  options.bulk_size = 64;

  std::vector<std::string> first;
  dojio::DirHandle paused;
  engine->submit(dojio::readdir(open_dir(*engine, dir.path(), resource), options, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (const auto& entry = result->item) {
                     first.emplace_back(entry->name);
                     if (first.size() == 2) {
                       paused = std::move(result->handle);
                       return dojio::OperationAction::Continue; // handle invalid: listing pauses
                     }
                   }
                   return dojio::OperationAction::Continue;
                 });
  engine->process(Mode::Batch);
  CHECK(first.size() == 2);
  REQUIRE(paused.valid());

  std::vector<std::string> rest;
  engine->submit(dojio::readdir(std::move(paused), options, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (const auto& entry = result->item) {
                     rest.emplace_back(entry->name);
                   }
                   return dojio::OperationAction::Continue;
                 });
  engine->process(Mode::Batch);
  // the moved-out handle keeps the listing on the entry the callback returned from
  REQUIRE(!rest.empty());
  CHECK(rest.front() == first.back());
  std::vector<std::string> all = first;
  all.insert(all.end(), rest.begin() + 1, rest.end());
  std::sort(all.begin(), all.end());
  CHECK(all.size() == static_cast<std::size_t>(count));
  CHECK(std::adjacent_find(all.begin(), all.end()) == all.end());
}

TEST_CASE("readdir on an invalid handle reports an error") {
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  bool failed = false;
  engine->submit(dojio::readdir(dojio::DirHandle{}, {}, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE_FALSE(result.has_value());
                   failed = true;
                   return dojio::OperationAction::Stop;
                 });
  engine->process(Mode::Batch);
  CHECK(failed);
}

TEST_CASE("readdir handles a directory with many entries and small bulks") {
  TempDir dir("large");
  constexpr std::int32_t count = 500;
  for (std::int32_t i = 0; i < count; i++) {
    dir.file(fmt::format("file_{:04d}.txt", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirOptions options;
  options.bulk_size = 7; // many getdents64 rounds
  const std::vector<std::string> names = list_dir(*engine, open_dir(*engine, dir.path(), resource), options, resource);
  CHECK(names.size() == static_cast<std::size_t>(count));
  std::vector<std::string> sorted = names;
  std::sort(sorted.begin(), sorted.end());
  CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
  CHECK(sorted.front() == "file_0000.txt");
  CHECK(sorted.back() == "file_0499.txt");
}

TEST_CASE("several readdir operations progress concurrently") {
  TempDir dir_a("conc_a");
  TempDir dir_b("conc_b");
  constexpr std::int32_t count = 40;
  for (std::int32_t i = 0; i < count; i++) {
    dir_a.file(fmt::format("a{:03d}", i));
    dir_b.file(fmt::format("b{:03d}", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  // open both directories first, then submit both listings before driving the engine
  dojio::DirHandle handle_a = open_dir(*engine, dir_a.path(), resource);
  dojio::DirHandle handle_b = open_dir(*engine, dir_b.path(), resource);

  std::vector<std::string> names_a;
  std::vector<std::string> names_b;
  bool done_a = false;
  bool done_b = false;
  dojio::ReaddirOptions options;
  options.bulk_size = 3;
  engine->submit(dojio::readdir(std::move(handle_a), options, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (!result->item.has_value()) {
                     done_a = true;
                     return dojio::OperationAction::Stop;
                   }
                   names_a.emplace_back(result->item->name);
                   return dojio::OperationAction::Continue;
                 });
  engine->submit(dojio::readdir(std::move(handle_b), options, resource),
                 [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                   REQUIRE(result.has_value());
                   if (!result->item.has_value()) {
                     done_b = true;
                     return dojio::OperationAction::Stop;
                   }
                   names_b.emplace_back(result->item->name);
                   return dojio::OperationAction::Continue;
                 });
  engine->process(Mode::Batch);
  CHECK(done_a);
  CHECK(done_b);
  CHECK(names_a.size() == static_cast<std::size_t>(count));
  CHECK(names_b.size() == static_cast<std::size_t>(count));
}

TEST_CASE("readdir can be paused and resumed repeatedly") {
  TempDir dir("repeat");
  constexpr std::int32_t count = 25;
  for (std::int32_t i = 0; i < count; i++) {
    dir.file(fmt::format("r{:03d}", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirOptions options;
  options.bulk_size = 64;
  dojio::DirHandle handle = open_dir(*engine, dir.path(), resource);

  std::vector<std::string> all;
  std::size_t pauses = 0;
  while (handle.valid()) {
    bool done = false;
    engine->submit(dojio::readdir(std::move(handle), options, resource),
                   [&](dojio::RingEngine&, dojio::ReadDirOp::result result) -> dojio::OperationAction {
                     REQUIRE(result.has_value());
                     if (!result->item.has_value()) {
                       done = true;
                       return dojio::OperationAction::Stop;
                     }
                     all.emplace_back(result->item->name);
                     if (all.size() % 3 == 0) {
                       handle = std::move(result->handle);
                       pauses += 1;
                       return dojio::OperationAction::Stop;
                     }
                     return dojio::OperationAction::Continue;
                   });
    engine->process(Mode::Batch);
    if (done) {
      break;
    }
  }
  CHECK(pauses > 0);
  // every pause re-delivers the interrupted entry, so the raw list may repeat;
  // all entries must still have been reported exactly once overall
  std::sort(all.begin(), all.end());
  all.erase(std::unique(all.begin(), all.end()), all.end());
  CHECK(all.size() == static_cast<std::size_t>(count));
}

TEST_CASE("DirHandle negative descriptor is invalid and parse_dir_entry rejects malformed records") {
  const dojio::DirHandle bad{dojio::FileDescriptor{-1}};
  CHECK_FALSE(bad.valid());

  dojio::DirEntry out{};
  // Construct a synthetic buffer with d_reclen = 4 (< header size 19)
  std::array<std::byte, 32> buf{};
  buf[16] = std::byte{4};
  buf[17] = std::byte{0};
  std::uint64_t cursor = 0;
  CHECK_FALSE(dojio::detail::parse_dir_entry(std::span<const std::byte>{buf}, cursor, out));

  // Huge cursor near uint64_t::max must not wrap around
  cursor = std::numeric_limits<std::uint64_t>::max() - 2U;
  CHECK_FALSE(dojio::detail::parse_dir_entry(std::span<const std::byte>{buf}, cursor, out));
}
