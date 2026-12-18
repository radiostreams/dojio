// demo_effio_find: a recursive directory listing driven by a
// dojio::effio::FiberScheduler — the effio (direct-style) edition of demo_async_find.
//
// Demonstrates: opendir_generator, the pull-based Generator built on algebraic effect
// handlers — each directory is listed with a lazy generator consumed as a normal
// single-pass range-for, so the recursive walk reads like synchronous code.
//
// Lists every entry under a root directory, depth-first and in order, like find(1).
//
// usage: demo_effio_find [OPTIONS] [PATH]
//   -L, --follow         follow symbolic links that point to directories
//   --maxdepth N         descend at most N levels (0 lists PATH only)
//   --type f|d|l         only report regular files (f), directories (d) or symlinks (l)
//   --name PATTERN       only report entries whose basename matches the shell pattern
//   -h, --help           print this help and exit

#include "demo_common.hpp"

#include <fnmatch.h>
#include <sys/stat.h>

#include <cstdint>
#include <cstdio> // for stderr
#include <filesystem>
#include <fmt/format.h>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <cxxopts.hpp>

#include <dojio/dojio.hpp>

namespace {

/// Optional --type filter mirroring find(1)'s -type.
std::optional<dojio::DirEntryType> parse_type(std::string_view text) {
  if (text == "f") {
    return dojio::DirEntryType::Regular;
  }
  if (text == "d") {
    return dojio::DirEntryType::Directory;
  }
  if (text == "l") {
    return dojio::DirEntryType::Symlink;
  }
  return std::nullopt;
}

/// Returns the basename of a traversed path (the last component).
std::string basename_of(std::string_view path) { return std::filesystem::path(path).filename().string(); }

/// Traversal options and output filtering mirroring find(1)'s flags.
struct Options {
  bool follow = false;
  std::uint64_t max_depth = std::numeric_limits<std::uint64_t>::max();
  std::optional<dojio::DirEntryType> type_filter;
  std::optional<std::string> name_pattern;

  void print(const std::string& path, dojio::DirEntryType entry_type) const {
    if (type_filter.has_value() && entry_type != *type_filter) {
      return;
    }
    if (name_pattern.has_value() && ::fnmatch(name_pattern->c_str(), basename_of(path).c_str(), 0) != 0) {
      return;
    }
    fmt::print("{}\n", path);
  }
};

/// Type of a path on disk (Unknown when stat/lstat fails).
dojio::DirEntryType type_of_path(const std::string& path, bool follow) {
  struct stat st {};
  const std::int32_t rc = follow ? ::stat(path.c_str(), &st) : ::lstat(path.c_str(), &st);
  if (rc != 0) {
    return dojio::DirEntryType::Unknown;
  }
  if (S_ISDIR(st.st_mode)) {
    return dojio::DirEntryType::Directory;
  }
  if (S_ISREG(st.st_mode)) {
    return dojio::DirEntryType::Regular;
  }
  if (S_ISLNK(st.st_mode)) {
    return dojio::DirEntryType::Symlink;
  }
  return dojio::DirEntryType::Unknown;
}

/// Direct-style recursive traversal of the directory at `dir_path` (which sits at
/// `depth`). Subdirectories are recursed into while depth + 1 < max_depth.
/// Returns false if any listing error occurred.
bool traverse_dir(const std::string& dir_path, std::uint64_t depth, const Options& opts) {
  auto entries = dojio::effio::opendir_generator(dir_path);
  if (!entries.has_value()) {
    fmt::print(stderr, "demo_effio_find: {}: {}\n", dir_path, dojio::describe(entries.error()));
    return false;
  }
  bool ok = true;
  for (const dojio::effio::DirEntryItem& item : *entries) {
    if (!item.entry.has_value()) {
      fmt::print(stderr, "demo_effio_find: {}: {}\n", dir_path, dojio::describe(item.entry.error()));
      return false;
    }
    const dojio::DirEntry& e = item.entry.value();
    const std::string full_path = dojio::demo::join_path(dir_path, std::string_view{e.name.data(), e.name.size()});
    opts.print(full_path, e.type);
    bool descend = (e.type == dojio::DirEntryType::Directory);
    if (!descend && opts.follow && e.type == dojio::DirEntryType::Symlink &&
        type_of_path(full_path, true) == dojio::DirEntryType::Directory) {
      descend = true;
    }
    if (descend && depth + 1 < opts.max_depth && !traverse_dir(full_path, depth + 1, opts)) {
      ok = false;
    }
  }
  return ok;
}

} // namespace

int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_effio_find",
                           "List a directory tree depth-first on a FiberScheduler using opendir_generator.");
  // clang-format off
  options.add_options()
      ("L,follow", "Follow symbolic links that point to directories")
      ("maxdepth", "Maximum number of levels to descend (0 lists PATH only)", cxxopts::value<std::uint64_t>(), "N")
      ("type", "Only report entries of this type: f (regular), d (directory), l (symlink)", cxxopts::value<std::string>(), "TYPE")
      ("name", "Only report entries whose basename matches this shell pattern", cxxopts::value<std::string>(), "PATTERN")
      ("path", "Root directory to list", cxxopts::value<std::string>()->default_value("."), "PATH")
      ("h,help", "Print this help and exit");
  // clang-format on
  options.parse_positional({"path"});
  options.show_positional_help();

  cxxopts::ParseResult args;
  if (const auto exit_code = dojio::demo::parse_cli_options(options, argc, argv, args); exit_code.has_value()) {
    return *exit_code;
  }

  Options opts;
  opts.follow = args.count("follow") != 0;
  if (args.count("maxdepth") != 0) {
    opts.max_depth = args["maxdepth"].as<std::uint64_t>();
  }
  if (args.count("type") != 0) {
    const std::string type = args["type"].as<std::string>();
    const std::optional<dojio::DirEntryType> parsed = parse_type(type);
    if (!parsed.has_value()) {
      fmt::print(stderr, "demo_effio_find: invalid --type '{}' (expected f, d or l)\n", type);
      return 1;
    }
    opts.type_filter = *parsed;
  }
  if (args.count("name") != 0) {
    opts.name_pattern = args["name"].as<std::string>();
  }

  const std::string root = args["path"].as<std::string>();
  auto run_res = dojio::effio::run(dojio::effio::SchedulerOptions{.ring = {.entries = 256}}, [&] {
    opts.print(root, type_of_path(root, opts.follow));
    return opts.max_depth > 0 ? traverse_dir(root, 0, opts) : true;
  });
  if (!run_res.has_value()) {
    fmt::print(stderr, "demo_effio_find: effio run failed\n");
    return 1;
  }
  return *run_res ? 0 : 1;
}
