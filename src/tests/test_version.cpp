#include <doctest/doctest.h>

#include <cstdint>
#include <tuple>

#include <dojio/version.hpp>

TEST_CASE("dojio_version reports a plausible packaged version") {
  const std::tuple<std::uint8_t, std::uint8_t, std::uint8_t> version = dojio::dojio_version();
  const std::uint8_t major = std::get<0>(version);
  const std::uint8_t minor = std::get<1>(version);
  const std::uint8_t patch = std::get<2>(version);

  // The exact version is release metadata that is bumped independently of the code, so it is
  // deliberately not asserted here. Only check that a real version was configured (not the
  // zero-initialized default) and that each component is a sane semantic versioning value.
  CHECK((major != 0 || minor != 0 || patch != 0));
  CHECK(major < 100);
  CHECK(minor < 100);
  CHECK(patch < 100);
}
