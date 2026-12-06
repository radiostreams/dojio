#include <doctest/doctest.h>

#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <memory_resource>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <dojio/dir.hpp>
#include <dojio/ring_engine.hpp>

namespace {

using Mode = dojio::RingEngine::ProcessMode;
using Action = dojio::OperationAction;

std::pmr::string to_pmr(std::string_view text, std::pmr::memory_resource* resource) {
  return std::pmr::string(text.data(), text.size(), resource);
}

class TempDir {
public:
  explicit TempDir(std::string_view tag) {
    static std::int32_t counter = 0;
    counter += 1;
    path_ = std::filesystem::temp_directory_path() / fmt::format("dojio_rec_{}_{}_{}", tag, ::getpid(), counter);
    std::filesystem::create_directories(path_);
  }

  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const { return path_; }

  void file(std::string_view name) const {
    const std::filesystem::path full = path_ / name;
    std::filesystem::create_directories(full.parent_path());
    std::ofstream(full) << "x";
  }

  void directory(std::string_view name) const { std::filesystem::create_directories(path_ / name); }

private:
  std::filesystem::path path_;
};

std::unique_ptr<dojio::RingEngine> make_engine() {
  auto result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(result.has_value());
  return std::move(result).value();
}

struct Listing {
  std::vector<std::string> paths;
  std::vector<dojio::DirEntryType> types;
  std::vector<std::string> errors;
  bool saw_done = false;
};

Listing run_list(dojio::RingEngine& engine, std::string_view root, dojio::ListRecursiveOptions options,
                 std::pmr::memory_resource* resource) {
  Listing listing;
  dojio::list_recursive(engine, to_pmr(root, resource), options, resource,
                        [&](dojio::RingEngine&, dojio::Result<dojio::DirItem> result) -> Action {
                          if (!result.has_value()) {
                            listing.errors.push_back(dojio::detail::describe(result.error()));
                            return Action::Continue;
                          }
                          if (std::holds_alternative<dojio::Done>(*result)) {
                            listing.saw_done = true;
                            return Action::Stop;
                          }
                          const dojio::DirEntry& entry = std::get<dojio::DirEntry>(*result);
                          listing.paths.emplace_back(entry.name);
                          listing.types.push_back(entry.type);
                          return Action::Continue;
                        });
  return listing;
}

/// True when the entries starting with prefix form one contiguous block.
bool is_contiguous_block(const std::vector<std::string>& paths, std::string_view prefix) {
  std::size_t first = paths.size();
  std::size_t last = 0;
  std::size_t count = 0;
  for (std::size_t i = 0; i < paths.size(); i++) {
    if (paths[i].starts_with(prefix)) {
      first = std::min(first, i);
      last = std::max(last, i);
      count += 1;
    }
  }
  return count == 0 || (last - first + 1) == count;
}

} // namespace

TEST_CASE("list_recursive lists every entry depth-first and reports Done") {
  TempDir dir("basic");
  dir.file("a.txt");
  dir.file("sub1/b.txt");
  dir.file("sub1/deep/c.txt");
  dir.file("sub2/d.txt");
  dir.directory("empty");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  const Listing listing = run_list(*engine, dir.path().string(), {}, resource);
  engine->process(Mode::Batch);

  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);

  const std::string root = dir.path().string();
  std::vector<std::string> sorted = listing.paths;
  std::sort(sorted.begin(), sorted.end());
  std::vector<std::string> expected{
      root,
      root + "/a.txt",
      root + "/empty",
      root + "/sub1",
      root + "/sub1/b.txt",
      root + "/sub1/deep",
      root + "/sub1/deep/c.txt",
      root + "/sub2",
      root + "/sub2/d.txt",
  };
  std::sort(expected.begin(), expected.end());
  CHECK(sorted == expected);

  // the root is reported first, Done last
  CHECK(listing.paths.front() == root);
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), "Done") == listing.paths.end());

  // strict depth-first: every subtree is one contiguous block
  CHECK(is_contiguous_block(listing.paths, root + "/sub1/"));
  CHECK(is_contiguous_block(listing.paths, root + "/sub1/deep/"));
  CHECK(is_contiguous_block(listing.paths, root + "/sub2/"));
}

TEST_CASE("list_recursive respects max_depth") {
  TempDir dir("depth");
  dir.file("a.txt");
  dir.file("sub/b.txt");
  dir.file("sub/deep/c.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  const std::string root = dir.path().string();

  dojio::ListRecursiveOptions depth0;
  depth0.max_depth = 0;
  const Listing only_root = run_list(*engine, root, depth0, resource);
  engine->process(Mode::Batch);
  CHECK(only_root.paths == std::vector<std::string>{root});
  CHECK(only_root.saw_done);

  dojio::ListRecursiveOptions depth1;
  depth1.max_depth = 1;
  const Listing one_level = run_list(*engine, root, depth1, resource);
  engine->process(Mode::Batch);
  std::vector<std::string> sorted = one_level.paths;
  std::sort(sorted.begin(), sorted.end());
  CHECK(sorted == std::vector<std::string>{root, root + "/a.txt", root + "/sub"});
}

TEST_CASE("list_recursive does not follow symlinks by default and can enable it") {
  TempDir dir("symlink");
  dir.file("real/inside.txt");
  const std::filesystem::path link = dir.path() / "link";
  std::error_code error;
  std::filesystem::create_directory_symlink(dir.path() / "real", link, error);
  if (error) {
    MESSAGE("symlinks are not supported here: " << error.message());
    return;
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  const std::string root = dir.path().string();
  const std::string link_path = root + "/link";

  const Listing without_follow = run_list(*engine, root, {}, resource);
  engine->process(Mode::Batch);
  CHECK(std::find(without_follow.paths.begin(), without_follow.paths.end(), link_path) != without_follow.paths.end());
  for (const std::string& path : without_follow.paths) {
    CHECK_FALSE(path.starts_with(link_path + "/"));
  }

  dojio::ListRecursiveOptions follow;
  follow.follow_symlinks = true;
  const Listing with_follow = run_list(*engine, root, follow, resource);
  engine->process(Mode::Batch);
  bool descended = false;
  for (const std::string& path : with_follow.paths) {
    descended = descended || path == link_path + "/inside.txt";
  }
  CHECK(descended);
}

TEST_CASE("list_recursive following a symlink to a file does not report an error") {
  TempDir dir("symlink_file");
  dir.file("real.txt");
  const std::filesystem::path link = dir.path() / "link";
  std::error_code error;
  std::filesystem::create_symlink(dir.path() / "real.txt", link, error);
  if (error) {
    MESSAGE("symlinks are not supported here: " << error.message());
    return;
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ListRecursiveOptions follow;
  follow.follow_symlinks = true;
  const Listing listing = run_list(*engine, dir.path().string(), follow, resource);
  engine->process(Mode::Batch);
  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), dir.path().string() + "/link") != listing.paths.end());
}

TEST_CASE("list_recursive stops when the callback returns Stop") {
  TempDir dir("stop");
  dir.file("a");
  dir.file("b");
  dir.file("c");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  std::vector<std::string> paths;
  bool saw_done = false;
  dojio::list_recursive(*engine, to_pmr(dir.path().string(), resource), {}, resource,
                        [&](dojio::RingEngine&, dojio::Result<dojio::DirItem> result) -> Action {
                          REQUIRE(result.has_value());
                          if (std::holds_alternative<dojio::Done>(*result)) {
                            saw_done = true;
                            return Action::Stop;
                          }
                          paths.emplace_back(std::get<dojio::DirEntry>(*result).name);
                          return paths.size() >= 2 ? Action::Stop : Action::Continue;
                        });
  engine->process(Mode::Batch);
  CHECK(paths.size() == 2);
  CHECK(saw_done);
}

TEST_CASE("list_recursive reports the error and Done for a missing root") {
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  const Listing listing = run_list(*engine, "/dojio/missing/root/path", {}, resource);
  engine->process(Mode::Batch);
  CHECK(listing.paths.empty());
  CHECK(listing.errors.size() == 1);
  CHECK(listing.saw_done);
}

TEST_CASE("list_recursive handles an empty directory") {
  TempDir dir("empty");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  const Listing listing = run_list(*engine, dir.path().string(), {}, resource);
  engine->process(Mode::Batch);
  CHECK(listing.paths == std::vector<std::string>{dir.path().string()});
  CHECK(listing.saw_done);
}

TEST_CASE("list_recursive works with a small readdir bulk size") {
  TempDir dir("bulk");
  for (std::int32_t i = 0; i < 10; i++) {
    dir.file(fmt::format("d{}/f{}.txt", i, i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ListRecursiveOptions options;
  options.readdir.bulk_size = 1;
  const Listing listing = run_list(*engine, dir.path().string(), options, resource);
  engine->process(Mode::Batch);
  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);
  CHECK(listing.paths.size() == 21); // root + 10 dirs + 10 files
}

TEST_CASE("list_recursive handles a deep tree") {
  TempDir dir("deep");
  std::filesystem::path current = dir.path();
  constexpr std::int32_t depth = 30;
  for (std::int32_t i = 0; i < depth; i++) {
    current = current / fmt::format("level{}", i);
  }
  std::filesystem::create_directories(current);
  std::ofstream(current / "leaf.txt") << "x";

  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  const Listing listing = run_list(*engine, dir.path().string(), {}, resource);
  engine->process(Mode::Batch);
  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);
  CHECK(listing.paths.size() == static_cast<std::size_t>(depth) + 2); // root + levels + leaf
  CHECK(listing.paths.front() == dir.path().string());
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), current.string() + "/leaf.txt") != listing.paths.end());
}

TEST_CASE("list_recursive lists a wide directory across many bulks") {
  TempDir dir("wide");
  constexpr std::int32_t count = 200;
  for (std::int32_t i = 0; i < count; i++) {
    dir.file(fmt::format("w{:04d}.txt", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ListRecursiveOptions options;
  options.readdir.bulk_size = 16;
  const Listing listing = run_list(*engine, dir.path().string(), options, resource);
  engine->process(Mode::Batch);
  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);
  CHECK(listing.paths.size() == static_cast<std::size_t>(count) + 1); // root + files
  std::vector<std::string> sorted = listing.paths;
  std::sort(sorted.begin(), sorted.end());
  CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
}

TEST_CASE("list_recursive reports a file used as the starting point") {
  TempDir dir("file_root");
  dir.file("only.txt");
  const std::string file_path = (dir.path() / "only.txt").string();
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  const Listing listing = run_list(*engine, file_path, {}, resource);
  engine->process(Mode::Batch);
  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);
  CHECK(listing.paths == std::vector<std::string>{file_path});
  REQUIRE(listing.types.size() == 1);
  CHECK(listing.types[0] == dojio::DirEntryType::Regular);
}
