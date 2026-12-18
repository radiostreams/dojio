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

/// Opens root, then drives one recursive walk into listing. Reported names are the
/// paths relative to the open point ("." for the root itself).
void run_list(dojio::RingEngine& engine, std::string_view root, dojio::ReaddirRecursiveOptions options,
              std::pmr::memory_resource* resource, Listing& listing) {
  engine.submit(dojio::opendir(to_pmr(root, resource)), [&listing, options, resource](dojio::RingEngine& ring,
                                                                                      dojio::OpenDirOp::result opened) {
    if (!opened.has_value()) {
      listing.errors.push_back(dojio::detail::describe(opened.error()));
      listing.saw_done = true;
      return;
    }
    dojio::readdir_recursive(ring, std::move(opened).value(), options, resource,
                             [&listing](dojio::RingEngine&, dojio::Result<dojio::DirRecursiveEntryOpt> result,
                                        dojio::RecursiveDirHandle&) -> Action {
                               if (!result.has_value()) {
                                 listing.errors.push_back(dojio::detail::describe(result.error()));
                                 return Action::Continue;
                               }
                               if (!result->has_value()) {
                                 listing.saw_done = true;
                                 return Action::Stop;
                               }
                               const dojio::DirEntry& entry = **result;
                               listing.paths.emplace_back(entry.name);
                               listing.types.push_back(entry.type);
                               return Action::Continue;
                             });
  });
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

TEST_CASE("readdir_recursive lists every entry depth-first and reports std::nullopt") {
  TempDir dir("basic");
  dir.file("a.txt");
  dir.file("sub1/b.txt");
  dir.file("sub1/deep/c.txt");
  dir.file("sub2/d.txt");
  dir.directory("empty");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  Listing listing;
  run_list(*engine, dir.path().string(), {}, resource, listing);
  engine->process(Mode::Batch);

  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);

  // the open point is reported as "." and every name is relative to it
  std::vector<std::string> sorted = listing.paths;
  std::sort(sorted.begin(), sorted.end());
  const std::vector<std::string> expected{".",         "a.txt",           "empty", "sub1",      "sub1/b.txt",
                                          "sub1/deep", "sub1/deep/c.txt", "sub2",  "sub2/d.txt"};
  std::vector<std::string> expected_sorted = expected;
  std::sort(expected_sorted.begin(), expected_sorted.end());
  CHECK(sorted == expected_sorted);

  CHECK(listing.paths.front() == ".");

  // strict depth-first: every subtree is one contiguous block
  CHECK(is_contiguous_block(listing.paths, "sub1/"));
  CHECK(is_contiguous_block(listing.paths, "sub1/deep/"));
  CHECK(is_contiguous_block(listing.paths, "sub2/"));
}

TEST_CASE("readdir_recursive respects max_depth") {
  TempDir dir("depth");
  dir.file("a.txt");
  dir.file("sub/b.txt");
  dir.file("sub/deep/c.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  dojio::ReaddirRecursiveOptions depth0;
  depth0.max_depth = 0;
  Listing only_root;
  run_list(*engine, dir.path().string(), depth0, resource, only_root);
  engine->process(Mode::Batch);
  CHECK(only_root.paths == std::vector<std::string>{"."});
  CHECK(only_root.saw_done);

  dojio::ReaddirRecursiveOptions depth1;
  depth1.max_depth = 1;
  Listing one_level;
  run_list(*engine, dir.path().string(), depth1, resource, one_level);
  engine->process(Mode::Batch);
  std::vector<std::string> sorted = one_level.paths;
  std::sort(sorted.begin(), sorted.end());
  CHECK(sorted == std::vector<std::string>{".", "a.txt", "sub"});
}

TEST_CASE("readdir_recursive does not follow symlinks by default and can enable it") {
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

  Listing without_follow;
  run_list(*engine, dir.path().string(), {}, resource, without_follow);
  engine->process(Mode::Batch);
  CHECK(std::find(without_follow.paths.begin(), without_follow.paths.end(), "link") != without_follow.paths.end());
  for (const std::string& path : without_follow.paths) {
    CHECK_FALSE(path.starts_with("link/"));
  }

  dojio::ReaddirRecursiveOptions follow;
  follow.follow_symlinks = true;
  Listing with_follow;
  run_list(*engine, dir.path().string(), follow, resource, with_follow);
  engine->process(Mode::Batch);
  CHECK(std::find(with_follow.paths.begin(), with_follow.paths.end(), "link/inside.txt") != with_follow.paths.end());
}

TEST_CASE("readdir_recursive following a symlink to a file does not report an error") {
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
  dojio::ReaddirRecursiveOptions follow;
  follow.follow_symlinks = true;
  Listing listing;
  run_list(*engine, dir.path().string(), follow, resource, listing);
  engine->process(Mode::Batch);
  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), "link") != listing.paths.end());
}

TEST_CASE("readdir_recursive stops when the callback returns Stop") {
  TempDir dir("stop");
  dir.file("a");
  dir.file("b");
  dir.file("c");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  std::vector<std::string> paths;
  bool saw_done = false;
  engine->submit(dojio::opendir(to_pmr(dir.path().string(), resource)),
                 [&](dojio::RingEngine& ring, dojio::OpenDirOp::result opened) {
                   REQUIRE(opened.has_value());
                   dojio::readdir_recursive(ring, std::move(opened).value(), {}, resource,
                                            [&](dojio::RingEngine&, dojio::Result<dojio::DirRecursiveEntryOpt> result,
                                                dojio::RecursiveDirHandle&) -> Action {
                                              REQUIRE(result.has_value());
                                              if (!result->has_value()) {
                                                saw_done = true;
                                                return Action::Stop;
                                              }
                                              paths.emplace_back(result->value().name);
                                              return paths.size() >= 2 ? Action::Stop : Action::Continue;
                                            });
                 });
  engine->process(Mode::Batch);
  // the walk ends without a trailing std::nullopt, exactly like readdir
  CHECK(paths.size() == 2);
  CHECK_FALSE(saw_done);
}

TEST_CASE("readdir_recursive reports the error for a missing root") {
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  Listing listing;
  run_list(*engine, "/dojio/missing/root/path", {}, resource, listing);
  engine->process(Mode::Batch);
  CHECK(listing.paths.empty());
  CHECK(listing.errors.size() == 1);
  CHECK(listing.saw_done);
}

TEST_CASE("readdir_recursive handles an empty directory") {
  TempDir dir("empty");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  Listing listing;
  run_list(*engine, dir.path().string(), {}, resource, listing);
  engine->process(Mode::Batch);
  CHECK(listing.paths == std::vector<std::string>{"."});
  CHECK(listing.saw_done);
}

TEST_CASE("readdir_recursive works with a small readdir bulk size") {
  TempDir dir("bulk");
  for (std::int32_t i = 0; i < 10; i++) {
    dir.file(fmt::format("d{}/f{}.txt", i, i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirRecursiveOptions options;
  options.readdir.bulk_size = 1;
  Listing listing;
  run_list(*engine, dir.path().string(), options, resource, listing);
  engine->process(Mode::Batch);
  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);
  CHECK(listing.paths.size() == 21); // root + 10 dirs + 10 files
}

TEST_CASE("readdir_recursive handles a deep tree") {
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
  Listing listing;
  run_list(*engine, dir.path().string(), {}, resource, listing);
  engine->process(Mode::Batch);
  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);
  CHECK(listing.paths.size() == static_cast<std::size_t>(depth) + 2); // root + levels + leaf
  CHECK(listing.paths.front() == ".");

  std::string leaf;
  for (std::int32_t i = 0; i < depth; i++) {
    leaf += fmt::format("level{}/", i);
  }
  leaf += "leaf.txt";
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), leaf) != listing.paths.end());
}

TEST_CASE("readdir_recursive lists a wide directory across many bulks") {
  TempDir dir("wide");
  constexpr std::int32_t count = 200;
  for (std::int32_t i = 0; i < count; i++) {
    dir.file(fmt::format("w{:04d}.txt", i));
  }
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirRecursiveOptions options;
  options.readdir.bulk_size = 16;
  Listing listing;
  run_list(*engine, dir.path().string(), options, resource, listing);
  engine->process(Mode::Batch);
  CHECK(listing.errors.empty());
  CHECK(listing.saw_done);
  CHECK(listing.paths.size() == static_cast<std::size_t>(count) + 1); // root + files
  std::vector<std::string> sorted = listing.paths;
  std::sort(sorted.begin(), sorted.end());
  CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
}

TEST_CASE("readdir_recursive reports a file used as the open point") {
  TempDir dir("file_root");
  dir.file("only.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  Listing listing;
  run_list(*engine, (dir.path() / "only.txt").string(), {}, resource, listing);
  engine->process(Mode::Batch);
  // the open point is a regular file, so opendir fails before the walk starts
  CHECK(listing.paths.empty());
  CHECK(listing.errors.size() == 1);
  CHECK(listing.saw_done);
}

TEST_CASE("readdir_recursive can pause and resume repeatedly through the tree") {
  TempDir dir("nested_pause");
  dir.file("sub/deep/a.txt");
  dir.file("sub/deep/b.txt");
  dir.file("top.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirRecursiveOptions options;

  dojio::DirHandle root;
  engine->submit(dojio::opendir(to_pmr(dir.path().string(), resource)),
                 [&](dojio::RingEngine&, dojio::OpenDirOp::result opened) {
                   REQUIRE(opened.has_value());
                   root = std::move(opened).value();
                 });
  engine->process(Mode::Batch);
  REQUIRE(root.valid());

  std::variant<dojio::DirHandle, dojio::RecursiveDirHandle> start = std::move(root);
  dojio::RecursiveDirHandle paused;
  std::vector<std::string> all;
  bool done = false;
  std::size_t pauses = 0;

  // each round delivers the entry it paused on again, then one new entry, so the walk
  // still makes progress and every entry is eventually seen
  for (std::int32_t round = 0; round < 100 && !done; round++) {
    std::vector<std::string> round_names;
    dojio::readdir_recursive(*engine, std::move(start), options, resource,
                             [&](dojio::RingEngine&, dojio::Result<dojio::DirRecursiveEntryOpt> result,
                                 dojio::RecursiveDirHandle& handle) -> Action {
                               REQUIRE(result.has_value());
                               if (!result->has_value()) {
                                 done = true;
                                 return Action::Stop;
                               }
                               all.emplace_back(result->value().name);
                               round_names.emplace_back(result->value().name);
                               if (round_names.size() == 2) {
                                 paused = std::move(handle);
                                 pauses += 1;
                                 return Action::Stop;
                               }
                               return Action::Continue;
                             });
    engine->process(Mode::Batch);
    if (done) {
      break;
    }
    REQUIRE(paused.valid());
    start = std::move(paused);
  }

  CHECK(done);
  CHECK(pauses > 0);
  std::sort(all.begin(), all.end());
  all.erase(std::unique(all.begin(), all.end()), all.end());
  const std::vector<std::string> expected{".", "sub", "sub/deep", "sub/deep/a.txt", "sub/deep/b.txt", "top.txt"};
  CHECK(all == expected);
}

TEST_CASE("readdir_recursive resumes on the interrupted entry") {
  TempDir dir("pause_recursive");
  dir.file("a/f1.txt");
  dir.file("b/f2.txt");
  dir.file("c.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirRecursiveOptions options;

  std::vector<std::string> before;
  std::string interrupted;
  dojio::RecursiveDirHandle paused;
  engine->submit(dojio::opendir(to_pmr(dir.path().string(), resource)),
                 [&](dojio::RingEngine& ring, dojio::OpenDirOp::result opened) {
                   REQUIRE(opened.has_value());
                   dojio::readdir_recursive(ring, std::move(opened).value(), options, resource,
                                            [&](dojio::RingEngine&, dojio::Result<dojio::DirRecursiveEntryOpt> result,
                                                dojio::RecursiveDirHandle& handle) -> Action {
                                              REQUIRE(result.has_value());
                                              REQUIRE(result->has_value());
                                              before.emplace_back(result->value().name);
                                              if (before.size() == 2) {
                                                interrupted = result->value().name;
                                                paused = std::move(handle);
                                                return Action::Stop;
                                              }
                                              return Action::Continue;
                                            });
                 });
  engine->process(Mode::Batch);
  REQUIRE(paused.valid());
  REQUIRE(before.size() == 2);

  std::vector<std::string> after;
  dojio::readdir_recursive(
      *engine, std::move(paused), options, resource,
      [&](dojio::RingEngine&, dojio::Result<dojio::DirRecursiveEntryOpt> result, dojio::RecursiveDirHandle&) -> Action {
        REQUIRE(result.has_value());
        if (!result->has_value()) {
          return Action::Stop;
        }
        after.emplace_back(result->value().name);
        return Action::Continue;
      });
  engine->process(Mode::Batch);

  // the interrupted entry is delivered again first, then the walk continues
  REQUIRE(!after.empty());
  CHECK(after.front() == interrupted);
  CHECK(after.front() == before.back());
  CHECK(after.size() > 1);
}

TEST_CASE("readdir_recursive with include_dot_entries does not recurse into dot or dot-dot") {
  TempDir dir("dot_entries_safe");
  dir.file("sub/file.txt");
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();

  dojio::ReaddirRecursiveOptions options;
  options.readdir.include_dot_entries = true;

  Listing listing;
  run_list(*engine, dir.path().string(), options, resource, listing);
  engine->process(Mode::Batch);

  CHECK(listing.saw_done);
  CHECK(listing.errors.empty());
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), "sub/file.txt") != listing.paths.end());
  // Sanity bound: must not loop infinitely or escape into parent directory
  CHECK(listing.paths.size() < 20U);
}

TEST_CASE("readdir_recursive rejects an invalid RecursiveDirHandle") {
  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  CHECK_THROWS_AS(dojio::readdir_recursive(*engine, dojio::RecursiveDirHandle{}, dojio::ReaddirRecursiveOptions{},
                                           resource,
                                           [](dojio::RingEngine&, dojio::Result<dojio::DirRecursiveEntryOpt>,
                                              dojio::RecursiveDirHandle&) { return Action::Stop; }),
                  std::logic_error);
}

TEST_CASE("readdir_recursive with follow_symlinks breaks symlink cycles and allows diamond links") {
  TempDir dir("symlink_cycle");
  dir.file("shared/leaf.txt");
  dir.directory("a/b");
  // Self-loop and ancestor-loop inside a/b
  std::filesystem::create_directory_symlink(dir.path(), dir.path() / "a" / "b" / "to_root");
  std::filesystem::create_directory_symlink(dir.path() / "a", dir.path() / "a" / "b" / "to_a");
  // Non-cyclic diamond link to shared/
  std::filesystem::create_directory_symlink(dir.path() / "shared", dir.path() / "a" / "diamond");

  auto resource = std::pmr::new_delete_resource();
  auto engine = make_engine();
  dojio::ReaddirRecursiveOptions options;
  options.follow_symlinks = true;

  Listing listing;
  run_list(*engine, dir.path().string(), options, resource, listing);
  engine->process(Mode::Batch);

  CHECK(listing.saw_done);
  CHECK(listing.errors.empty());
  // Both shared/leaf.txt and a/diamond/leaf.txt are visited, while cycles terminate cleanly
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), "shared/leaf.txt") != listing.paths.end());
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), "a/diamond/leaf.txt") != listing.paths.end());
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), "a/b/to_root") != listing.paths.end());
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), "a/b/to_a") != listing.paths.end());
  // Must not have descended into the cycles
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), "a/b/to_root/shared") == listing.paths.end());
  CHECK(std::find(listing.paths.begin(), listing.paths.end(), "a/b/to_a/b") == listing.paths.end());
}
