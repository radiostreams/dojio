#include <doctest/doctest.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory_resource>
#include <string>
#include <variant>

#include <fmt/format.h>

#include <dojio/dojio.hpp>

namespace {

std::string make_tmp_path(const std::string& tag) {
  static std::int32_t counter = 0;
  counter += 1;
  return (std::filesystem::temp_directory_path() / fmt::format("dojio_mkdirec_{}_{}_{}", tag, ::getpid(), counter))
      .string();
}

bool is_dir(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

void make_file(const std::string& path) {
  const std::int32_t fd = static_cast<std::int32_t>(::open(path.c_str(), O_CREAT | O_RDWR, 0644));
  REQUIRE(fd >= 0);
  ::close(fd);
}

/// Counts the allocations routed through a memory resource, so a test can assert that
/// mkdir_recursive() actually used the caller-provided resource.
class CountingResource final : public std::pmr::memory_resource {
public:
  std::uint64_t allocations = 0;

private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    allocations += 1;
    return std::pmr::new_delete_resource()->allocate(bytes, alignment);
  }

  void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
    std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
  }

  [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
};

} // namespace

TEST_CASE("mkdir_recursive creates every missing parent asynchronously") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string base = make_tmp_path("all_parents");
    REQUIRE(::mkdir(base.c_str(), 0755) == 0);
    const std::string deep = base + "/a/b/c/d/e";

    bool done = false;
    dojio::mkdir_recursive(*engine, deep, dojio::k_default_directory_mode,
                           [&](dojio::RingEngine&, dojio::Result<void> r) {
                             REQUIRE(r.has_value());
                             done = true;
                           });
    // fully asynchronous: the callback cannot have run before process() drives the ring
    CHECK_FALSE(done);
    CHECK(engine->process(Mode::Batch) > 0);
    CHECK(done);
    CHECK(is_dir(base + "/a"));
    CHECK(is_dir(base + "/a/b"));
    CHECK(is_dir(base + "/a/b/c"));
    CHECK(is_dir(base + "/a/b/c/d"));
    CHECK(is_dir(deep));
    // the probing mkdirat calls (ENOENT) are themselves failed operations, but the
    // chain leaves nothing pending once it has completed
    CHECK(engine->count_operations(State::Pending) == 0);
    std::filesystem::remove_all(base);
  }
}

TEST_CASE("mkdir_recursive is idempotent on an already existing tree") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    using State = dojio::RingEngine::OperationState;
    const std::string base = make_tmp_path("idempotent");
    REQUIRE(::mkdir(base.c_str(), 0755) == 0);
    const std::string deep = base + "/a/b/c";

    std::int32_t successes = 0;
    for (std::int32_t i = 0; i < 2; i += 1) {
      dojio::mkdir_recursive(*engine, deep, dojio::k_default_directory_mode,
                             [&](dojio::RingEngine&, dojio::Result<void> r) {
                               REQUIRE(r.has_value());
                               successes += 1;
                             });
      engine->process(Mode::Batch);
    }
    CHECK(successes == 2);
    CHECK(is_dir(deep));
    // the second call accepts the existing final component without failing
    CHECK(engine->count_operations(State::Pending) == 0);
    std::filesystem::remove_all(base);
  }
}

TEST_CASE("mkdir_recursive creates only the missing tail of the tree") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  const std::string base = make_tmp_path("missing_tail");
  REQUIRE(::mkdir(base.c_str(), 0755) == 0);
  REQUIRE(::mkdir((base + "/a").c_str(), 0755) == 0);

  bool done = false;
  dojio::mkdir_recursive(*engine, base + "/a/b/c", dojio::k_default_directory_mode,
                         [&](dojio::RingEngine&, dojio::Result<void> r) {
                           REQUIRE(r.has_value());
                           done = true;
                         });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(done);
  CHECK(is_dir(base + "/a"));
  CHECK(is_dir(base + "/a/b"));
  CHECK(is_dir(base + "/a/b/c"));
  std::filesystem::remove_all(base);
}

TEST_CASE("mkdir_recursive fails with EEXIST when the final component is a regular file") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using State = dojio::RingEngine::OperationState;
    const std::string base = make_tmp_path("final_file");
    REQUIRE(::mkdir(base.c_str(), 0755) == 0);
    const std::string file = base + "/file";
    make_file(file);

    bool failed = false;
    dojio::mkdir_recursive(*engine, file, dojio::k_default_directory_mode,
                           [&](dojio::RingEngine&, dojio::Result<void> r) {
                             failed = true;
                             CHECK_FALSE(r.has_value());
                             REQUIRE(std::holds_alternative<dojio::IoError>(r.error()));
                             CHECK(std::get<dojio::IoError>(r.error()).value == -EEXIST);
                           });
    engine->process(dojio::RingEngine::ProcessMode::Batch);
    CHECK(failed);
    CHECK(engine->count_operations(State::Pending) == 0);
    std::filesystem::remove_all(base);
  }
}

TEST_CASE("mkdir_recursive fails with ENOTDIR when an intermediate component is a file") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  const std::string base = make_tmp_path("intermediate_file");
  REQUIRE(::mkdir(base.c_str(), 0755) == 0);
  const std::string file = base + "/file";
  make_file(file);

  bool failed = false;
  dojio::mkdir_recursive(*engine, file + "/child/grandchild", dojio::k_default_directory_mode,
                         [&](dojio::RingEngine&, dojio::Result<void> r) {
                           failed = true;
                           CHECK_FALSE(r.has_value());
                           REQUIRE(std::holds_alternative<dojio::IoError>(r.error()));
                           CHECK(std::get<dojio::IoError>(r.error()).value == -ENOTDIR);
                         });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(failed);
  CHECK_FALSE(is_dir(file + "/child"));
  std::filesystem::remove_all(base);
}

TEST_CASE("mkdir_recursive accepts trailing slashes and strips them") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  const std::string base = make_tmp_path("trailing_slash");
  REQUIRE(::mkdir(base.c_str(), 0755) == 0);

  bool done = false;
  dojio::mkdir_recursive(*engine, base + "/a/b///", dojio::k_default_directory_mode,
                         [&](dojio::RingEngine&, dojio::Result<void> r) {
                           REQUIRE(r.has_value());
                           done = true;
                         });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(done);
  CHECK(is_dir(base + "/a/b"));
  std::filesystem::remove_all(base);
}

TEST_CASE("mkdir_recursive creates a tree relative to a directory descriptor") {
  for (const bool sqpoll : {true, false}) {
    CAPTURE(sqpoll);
    auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64, .sqpoll = sqpoll});
    REQUIRE(ring_engine_result.has_value());
    auto engine = std::move(ring_engine_result).value();
    using Mode = dojio::RingEngine::ProcessMode;
    const std::string base = make_tmp_path("dirfd");
    REQUIRE(::mkdir(base.c_str(), 0755) == 0);

    dojio::FileDescriptor dirfd{-1};
    engine->submit(dojio::open(base, dojio::OpenFlag::read),
                   [&](dojio::RingEngine&, dojio::Result<dojio::OpenAtResult> r) {
                     REQUIRE(r.has_value());
                     dirfd = r->fd;
                   });
    engine->process(Mode::Batch);
    REQUIRE(dirfd.value() >= 0);

    bool done = false;
    dojio::mkdir_recursive(*engine, dirfd, "x/y/z", dojio::k_default_directory_mode,
                           [&](dojio::RingEngine&, dojio::Result<void> r) {
                             REQUIRE(r.has_value());
                             done = true;
                           });
    engine->process(Mode::Batch);
    CHECK(done);
    CHECK(is_dir(base + "/x"));
    CHECK(is_dir(base + "/x/y"));
    CHECK(is_dir(base + "/x/y/z"));

    engine->submit(dojio::close(dirfd), [](dojio::RingEngine&, dojio::Result<dojio::CloseResult>) {});
    engine->process(Mode::Batch);
    std::filesystem::remove_all(base);
  }
}

TEST_CASE("mkdir_recursive can be chained from a completion callback") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  using Mode = dojio::RingEngine::ProcessMode;
  const std::string base = make_tmp_path("chained");
  REQUIRE(::mkdir(base.c_str(), 0755) == 0);
  const std::string second = base + "/a/b/c";

  std::int32_t done = 0;
  dojio::mkdir_recursive(*engine, base + "/a", dojio::k_default_directory_mode,
                         [&](dojio::RingEngine& ring, dojio::Result<void> r) {
                           REQUIRE(r.has_value());
                           done += 1;
                           // a second recursive creation submitted from the first one's callback
                           dojio::mkdir_recursive(ring, second, dojio::k_default_directory_mode,
                                                  [&](dojio::RingEngine&, dojio::Result<void> r2) {
                                                    REQUIRE(r2.has_value());
                                                    done += 1;
                                                  });
                         });
  // a single Batch drains both chained recursive creations
  engine->process(Mode::Batch);
  CHECK(done == 2);
  CHECK(is_dir(second));
  std::filesystem::remove_all(base);
}

TEST_CASE("mkdir_recursive handles a deep path without recursing on the C++ stack") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 256});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  using Mode = dojio::RingEngine::ProcessMode;
  const std::string base = make_tmp_path("deep");
  REQUIRE(::mkdir(base.c_str(), 0755) == 0);

  std::string deep = base;
  constexpr std::int32_t depth = 200;
  for (std::int32_t i = 0; i < depth; i += 1) {
    deep += fmt::format("/d{}", i);
  }

  bool done = false;
  dojio::mkdir_recursive(*engine, deep, dojio::k_default_directory_mode,
                         [&](dojio::RingEngine&, dojio::Result<void> r) {
                           REQUIRE(r.has_value());
                           done = true;
                         });
  engine->process(Mode::Batch);
  CHECK(done);
  CHECK(is_dir(deep));
  std::filesystem::remove_all(base);
}

TEST_CASE("mkdir_recursive on the empty path and the root succeeds immediately") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  using State = dojio::RingEngine::OperationState;

  std::int32_t successes = 0;
  dojio::mkdir_recursive(*engine, std::string{}, dojio::k_default_directory_mode,
                         [&](dojio::RingEngine&, dojio::Result<void> r) {
                           REQUIRE(r.has_value());
                           successes += 1;
                         });
  dojio::mkdir_recursive(*engine, std::string{"/"}, dojio::k_default_directory_mode,
                         [&](dojio::RingEngine&, dojio::Result<void> r) {
                           REQUIRE(r.has_value());
                           successes += 1;
                         });
  CHECK(successes == 2);
  CHECK(engine->count_operations(State::Pending) == 0);
  CHECK(engine->count_operations(State::Failed) == 0);
}

TEST_CASE("mkdir_recursive allocates its internal state from the provided resource") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  const std::string base = make_tmp_path("resource");
  REQUIRE(::mkdir(base.c_str(), 0755) == 0);
  const std::string deep = base + "/a/b/c";

  CountingResource resource;
  bool done = false;
  dojio::mkdir_recursive(
      *engine, deep, dojio::k_default_directory_mode,
      [&](dojio::RingEngine&, dojio::Result<void> r) {
        REQUIRE(r.has_value());
        done = true;
      },
      &resource);
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(done);
  CHECK(is_dir(deep));
  // the state, its path lists and the chained callbacks all came from resource
  CHECK(resource.allocations > 0);
  std::filesystem::remove_all(base);
}

TEST_CASE("mkdir_recursive collapses consecutive slashes and rejects embedded NUL") {
  auto ring_engine_result = dojio::RingEngine::create(dojio::RingEngineOptions{.entries = 64});
  REQUIRE(ring_engine_result.has_value());
  auto engine = std::move(ring_engine_result).value();
  const std::string base = make_tmp_path("slashes");
  REQUIRE(::mkdir(base.c_str(), 0755) == 0);

  bool ok = false;
  dojio::mkdir_recursive(*engine, base + "//a///b//c/", dojio::k_default_directory_mode,
                         [&](dojio::RingEngine&, dojio::Result<void> r) {
                           REQUIRE(r.has_value());
                           ok = true;
                         });
  engine->process(dojio::RingEngine::ProcessMode::Batch);
  CHECK(ok);
  CHECK(is_dir(base + "/a/b/c"));

  std::string nul_path = base + "/bad";
  nul_path.push_back('\0');
  nul_path += "tail";
  bool rejected = false;
  dojio::mkdir_recursive(*engine, nul_path, dojio::k_default_directory_mode,
                         [&](dojio::RingEngine&, dojio::Result<void> r) {
                           CHECK_FALSE(r.has_value());
                           REQUIRE(std::holds_alternative<dojio::IoError>(r.error()));
                           CHECK(std::get<dojio::IoError>(r.error()).value == -EINVAL);
                           rejected = true;
                         });
  CHECK(rejected);

  std::filesystem::remove_all(base);
}
