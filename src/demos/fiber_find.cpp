// demo_find, fiber + algebraic-effects edition: a recursive directory listing driven
// by a dojio::fiber::FiberScheduler (opendir + readdir through DirStream) wrapped in a
// dojio::effect::deep::try_with handler.
//
// Lists every entry under a root directory, depth-first and in order, like find(1).
// The traversal is plain recursive direct-style code: it performs a custom
// EmitEntryEffect for every discovered entry, completely decoupled from
// filtering/printing. The handler installed around the traversal applies the --type /
// --name filters and prints matching paths — while SubmitIoEffect (the opendir/readdir
// underneath) is delegated automatically to the enclosing FiberScheduler handler.
// That is OCaml 5-style composable effects: the I/O effect and the user effect share
// one fiber stack.
//
// usage: demo_fiber_find [OPTIONS] [PATH]
//   -L, --follow         follow symbolic links that point to directories
//   --maxdepth N         descend at most N levels (0 lists PATH only)
//   --type f|d|l         only report regular files (f), directories (d) or symlinks (l)
//   --name PATTERN       only report entries whose basename matches the shell pattern
//   -h, --help           print this help and exit

#include <fnmatch.h>
#include <sys/stat.h>

#include <cstdint>
#include <cstdio> // for stderr
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <cxxopts.hpp>

#include <dojio/dojio.hpp>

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

/// Custom user effect: emitted by the traversal for every discovered entry and handled
/// locally by the filtering/printing handler in main.
struct EmitEntryEffect {
  std::string path;
  dojio::DirEntryType type = dojio::DirEntryType::Unknown;
  using result_type = void;
};

/// Traversal options mirroring find(1)'s flags.
struct Options {
  bool follow = false;
  std::uint64_t max_depth = std::numeric_limits<std::uint64_t>::max();
  dojio::ReaddirOptions readdir{.bulk_size = 64};
};

/// Type of a path on disk (Unknown when stat fails).
dojio::DirEntryType type_of_path(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) {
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
/// `depth`). Every discovered entry is emitted through EmitEntryEffect; subdirectories
/// are recursed into while depth + 1 < max_depth. All I/O goes through the enclosing
/// FiberScheduler via dojio::fiber::open_dir / DirStream.
void traverse_dir(const std::string& dir_path, std::uint64_t depth, const Options& opts, bool& had_error) {
  auto opened = dojio::fiber::open_dir(dir_path);
  if (!opened.has_value()) {
    fmt::print(stderr, "demo_find: {}: {}\n", dir_path, dojio::detail::describe(opened.error()));
    had_error = true;
    return;
  }
  dojio::fiber::DirStream stream{std::move(*opened), opts.readdir};
  for (;;) {
    auto entry = stream.next();
    if (!entry.has_value()) {
      fmt::print(stderr, "demo_find: {}: {}\n", dir_path, dojio::detail::describe(entry.error()));
      had_error = true;
      return;
    }
    if (!entry->has_value()) {
      return; // end of directory
    }
    const dojio::DirEntry& e = entry->value();
    std::string full_path = dir_path + "/" + std::string(e.name.data(), e.name.size());
    dojio::effect::perform(EmitEntryEffect{full_path, e.type});
    bool descend = (e.type == dojio::DirEntryType::Directory);
    if (!descend && opts.follow && e.type == dojio::DirEntryType::Symlink &&
        type_of_path(full_path) == dojio::DirEntryType::Directory) {
      descend = true;
    }
    if (descend && depth + 1 < opts.max_depth) {
      traverse_dir(full_path, depth + 1, opts, had_error);
    }
  }
}

} // namespace

int main(int argc, char** argv) { // main() signature is the C runtime ABI
  cxxopts::Options options("demo_fiber_find",
                           "List a directory tree depth-first on a FiberScheduler with a custom algebraic effect.");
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
      fmt::print(stderr, "demo_find: invalid --type '{}' (expected f, d or l)\n", type);
      return 1;
    }
  }
  const std::string name_pattern = args.count("name") != 0 ? args["name"].as<std::string>() : std::string{};
  const bool has_name_pattern = args.count("name") != 0;

  Options opts;
  opts.follow = args.count("follow") != 0;
  if (args.count("maxdepth") != 0) {
    opts.max_depth = args["maxdepth"].as<std::uint64_t>();
  }

  const std::string root = args["path"].as<std::string>();
  bool had_error = false;

  auto run_res = dojio::fiber::run(dojio::fiber::SchedulerOptions{.ring = {.entries = 256}}, [&] {
    // the traversal performs EmitEntryEffect, handled right here; the SubmitIoEffect
    // underneath (opendir/readdir) bubbles to the FiberScheduler's handler.
    //
    // The clause must NOT resume() inline: resuming a deep continuation re-enters the
    // drive loop on the C stack, so one nested frame chain would pile up per emitted
    // entry until the fiber stack overflows (a large tree like nixpkgs dies after a
    // few hundred entries). Instead the clause parks the continuation; try_with then
    // returns and the driver loop below resumes the parked continuations one at a
    // time, keeping the C stack depth constant however many entries the tree holds.
    std::vector<dojio::effect::Continuation<void, void>> pending;
    dojio::effect::deep::try_with(
        [&] {
          dojio::effect::perform(EmitEntryEffect{root, type_of_path(root)});
          if (opts.max_depth > 0) {
            traverse_dir(root, 0, opts, had_error);
          }
        },
        dojio::effect::handlers(dojio::effect::on<EmitEntryEffect>([&](EmitEntryEffect eff, auto& k) {
          const bool type_ok = !type_filter.set || eff.type == type_filter.type;
          const bool name_ok =
              !has_name_pattern || ::fnmatch(name_pattern.c_str(), basename_of(eff.path).c_str(), 0) == 0;
          if (type_ok && name_ok) {
            fmt::print("{}\n", eff.path);
          }
          // handled, but the rest of the traversal is resumed by the driver loop
          pending.push_back(std::move(k));
        })));
    while (!pending.empty()) {
      dojio::effect::Continuation<void, void> k = std::move(pending.back());
      pending.pop_back();
      std::move(k).resume();
    }
  });
  if (!run_res.has_value()) {
    fmt::print(stderr, "demo_find: fiber run failed\n");
    return 1;
  }
  return had_error ? 1 : 0;
}
