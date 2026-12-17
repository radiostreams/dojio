// demo_async_find: an asynchronous, io_uring-driven recursive directory listing.
//
// Demonstrates: readdir_recursive — the library's async find(1) — driven by a single
// dojio::RingEngine with plain completion callbacks (no fibers).
//
// Lists every entry under a root directory, depth-first and in order, like find(1),
// but drives the traversal through a dojio::RingEngine (opendir + readdir) instead
// of blocking POSIX calls. The traversal is asynchronous: after every getdents64 bulk
// the listing resubmits itself, so the process() loop keeps making progress.
//
// usage: demo_async_find [OPTIONS] [PATH]
//   -L, --follow         follow symbolic links that point to directories
//   --maxdepth N         descend at most N levels (0 lists PATH only)
//   --type f|d|l         only report regular files (f), directories (d) or symlinks (l)
//   --name PATTERN       only report entries whose basename matches the shell pattern
//   -h, --help           print this help and exit

#include <fnmatch.h>

#include <cstdint>
#include <cstdio> // for stderr
#include <filesystem>
#include <fmt/format.h>
#include <memory_resource>
#include <string>
#include <string_view>

#include <cxxopts.hpp>

#include <dojio/dir.hpp>
#include <dojio/result.hpp>
#include <dojio/ring_engine.hpp>

namespace {

/// Optional filter mirroring find(1)'s -type.
struct TypeFilter {
  bool set = false;
  dojio::DirEntryType type = dojio::DirEntryType::Unknown;
};

/// Parses a find(1)-style -type letter (f, d, l). Returns false on an unknown letter.
bool parse_type(std::string_view text, TypeFilter& filter) {
  if (text == "f") {
    filter = TypeFilter{true, dojio::DirEntryType::Regular};
  } else if (text == "d") {
    filter = TypeFilter{true, dojio::DirEntryType::Directory};
  } else if (text == "l") {
    filter = TypeFilter{true, dojio::DirEntryType::Symlink};
  } else {
    return false;
  }
  return true;
}

/// Returns the basename of a traversed path (the last component).
std::string basename_of(std::string_view path) { return std::filesystem::path(path).filename().string(); }

} // namespace

int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_async_find",
                           "Asynchronously list a directory tree depth-first through a dojio RingEngine.");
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
  try {
    args = options.parse(argc, argv);
  } catch (const cxxopts::exceptions::exception& error) {
    fmt::print(stderr, "{}: {}\n\n{}", options.program(), error.what(), options.help());
    return 1;
  }
  if (args.count("help") != 0) {
    fmt::print("{}", options.help());
    return 0;
  }

  TypeFilter type_filter;
  if (args.count("type") != 0) {
    const std::string type = args["type"].as<std::string>();
    if (!parse_type(type, type_filter)) {
      fmt::print(stderr, "demo_async_find: invalid --type '{}' (expected f, d or l)\n", type);
      return 1;
    }
  }
  const std::string name_pattern = args.count("name") != 0 ? args["name"].as<std::string>() : std::string{};
  const bool has_name_pattern = args.count("name") != 0;

  dojio::ReaddirRecursiveOptions list_options;
  list_options.follow_symlinks = args.count("follow") != 0;
  if (args.count("maxdepth") != 0) {
    list_options.max_depth = args["maxdepth"].as<std::uint64_t>();
  }
  list_options.readdir.bulk_size = 64;

  auto engine = dojio::result_or_fail(dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 256}),
                                      "demo_async_find: ring engine");
  dojio::PoolOptions pool_opts;
  pool_opts.largest_required_pool_block = 65536;
  dojio::UnsynchronizedPoolResource pool(pool_opts, std::pmr::get_default_resource());
  auto* resource = &pool;

  const std::string root = args["path"].as<std::string>();
  std::pmr::string root_path(root.data(), root.size(), resource);

  bool had_error = false;
  // open the root, then drive the recursive walk relative to that open point; the
  // reported names are relative to it, so the demo prefixes its own root for display
  engine->submit(dojio::opendir(std::move(root_path)), [&](dojio::RingEngine& ring, dojio::OpenDirOp::result opened) {
    if (!opened.has_value()) {
      fmt::print(stderr, "demo_async_find: {}: {}\n", root, dojio::describe(opened.error()));
      had_error = true;
      return;
    }
    dojio::readdir_recursive(ring, std::move(opened).value(), list_options, resource,
                             [&](dojio::RingEngine&, dojio::Result<dojio::DirRecursiveEntryOpt> result,
                                 dojio::RecursiveDirHandle&) -> dojio::OperationAction {
                               if (!result.has_value()) {
                                 fmt::print(stderr, "demo_async_find: {}: {}\n", root, dojio::describe(result.error()));
                                 had_error = true;
                                 return dojio::OperationAction::Continue;
                               }
                               if (!result->has_value()) {
                                 return dojio::OperationAction::Stop;
                               }
                               const dojio::DirEntry& entry = **result;
                               if (type_filter.set && entry.type != type_filter.type) {
                                 return dojio::OperationAction::Continue;
                               }
                               if (has_name_pattern &&
                                   ::fnmatch(name_pattern.c_str(), basename_of(entry.name).c_str(), 0) != 0) {
                                 return dojio::OperationAction::Continue;
                               }
                               if (entry.name == ".") {
                                 fmt::print("{}\n", root);
                               } else if (!root.empty() && root.back() == '/') {
                                 fmt::print("{}{}\n", root, entry.name);
                               } else {
                                 fmt::print("{}/{}\n", root, entry.name);
                               }
                               return dojio::OperationAction::Continue;
                             });
  });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  return had_error ? 1 : 0;
}
