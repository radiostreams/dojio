#include <doctest/doctest.h>

#include <cstddef>
#include <stdexcept>
#include <type_traits>

#include <dojio/bitset.hpp>
#include <dojio/flag.hpp>

namespace {

/// A small 8-bit flag set used by most of the tests.
struct Permissions : dojio::FlagCRTP<Permissions, 8> {
  static constexpr auto read = dojio::FlagValue<Permissions>(0);
  static constexpr auto write = dojio::FlagValue<Permissions>(1);
  static constexpr auto execute = dojio::FlagValue<Permissions>(2);
};

/// A second, unrelated flag type: its values must not combine with Permissions.
struct Signals : dojio::FlagCRTP<Signals, 8> {
  static constexpr auto first = dojio::FlagValue<Signals>(0);
};

/// A flag set wider than a single 32-bit block, to exercise multi-block storage.
struct Wide : dojio::FlagCRTP<Wide, 64> {
  static constexpr auto bit0 = dojio::FlagValue<Wide>(0);
  static constexpr auto bit31 = dojio::FlagValue<Wide>(31);
  static constexpr auto bit32 = dojio::FlagValue<Wide>(32);
  static constexpr auto bit63 = dojio::FlagValue<Wide>(63);
};

// ---------------------------------------------------------------------------
// compile-time checks: the whole flag API must be usable in constant expressions
// and must keep unrelated flag types apart
// ---------------------------------------------------------------------------

static_assert(Permissions::bit_count == 8);
static_assert(dojio::FlagCRTP<Permissions, 8>::bit_count == 8);

// a named flag converts to its own flag set, and to nothing else
static_assert(std::is_convertible_v<dojio::FlagValue<Permissions>, Permissions>);
static_assert(!std::is_convertible_v<dojio::FlagValue<Signals>, Permissions>);
static_assert(!std::is_convertible_v<Permissions, Signals>);

constexpr Permissions rw = Permissions::read | Permissions::write;
static_assert(rw.test(0));
static_assert(rw.test(1));
static_assert(!rw.test(2));
static_assert(rw.count() == 2);
static_assert(rw.any());
static_assert(!rw.none());
static_assert(rw == (Permissions::read | Permissions::write));
static_assert(rw != Permissions::read);

static_assert((Permissions::read & Permissions::read).test(0));
static_assert((Permissions::read & Permissions::write).none());
static_assert((Permissions::read ^ Permissions::read).none());
static_assert((Permissions::read ^ Permissions::write).count() == 2);
static_assert((~Permissions::read).count() == 7);
static_assert(!(~Permissions::read).test(0));
static_assert((~Permissions::read).test(1));

constexpr Permissions built = [] {
  Permissions flag;
  flag.set(0);
  flag.set(1);
  flag.clear(0);
  return flag;
}();
static_assert(built.count() == 1);
static_assert(built.test(1));

// multi-block flag sets keep working past bit 31
static_assert((Wide::bit0 | Wide::bit31 | Wide::bit32 | Wide::bit63).count() == 4);
static_assert(static_cast<Wide>(Wide::bit32).test(32));
static_assert(static_cast<Wide>(Wide::bit63).test(63));
static_assert((~Wide::bit0).count() == 63);

} // namespace

TEST_CASE("FlagValue converts to a flag set with its bit set") {
  const Permissions flag = Permissions::read;
  CHECK(flag.test(0));
  CHECK_FALSE(flag.test(1));
  CHECK(flag.count() == 1);
}

TEST_CASE("FlagValue exposes its bit index") {
  CHECK(Permissions::read.bit() == 0);
  CHECK(Permissions::write.bit() == 1);
  CHECK(Permissions::execute.bit() == 2);
}

TEST_CASE("operator| combines flags") {
  const Permissions combined = Permissions::read | Permissions::write;
  CHECK(combined.test(0));
  CHECK(combined.test(1));
  CHECK_FALSE(combined.test(2));
  CHECK(combined.count() == 2);
  CHECK(combined == (Permissions::read | Permissions::write));
  CHECK(combined == (Permissions::write | Permissions::read));
}

TEST_CASE("operator& keeps the common bits") {
  const Permissions combined = Permissions::read | Permissions::write;
  CHECK((combined & Permissions::read) == Permissions::read);
  CHECK((combined & Permissions::execute).none());
  CHECK((combined & combined) == combined);
}

TEST_CASE("operator^ keeps the differing bits") {
  const Permissions combined = Permissions::read | Permissions::write;
  CHECK((combined ^ Permissions::read) == Permissions::write);
  CHECK((combined ^ combined).none());
}

TEST_CASE("operator~ flips the bits inside the flag width") {
  const Permissions empty;
  const Permissions full = ~empty;
  CHECK(full.count() == 8);
  CHECK(full.any());
  CHECK((~Permissions::read).count() == 7);
  CHECK_FALSE((~Permissions::read).test(0));
  CHECK((~Permissions::read).test(1));
}

TEST_CASE("compound assignment operators") {
  Permissions flag;
  flag |= Permissions::read;
  CHECK(flag == Permissions::read);
  flag |= Permissions::write;
  CHECK(flag.count() == 2);
  flag &= Permissions::read;
  CHECK(flag == Permissions::read);
  flag ^= Permissions::read;
  CHECK(flag.none());
}

TEST_CASE("set, clear and reset return the flag set") {
  Permissions flag;
  CHECK(flag.none());
  CHECK(flag.set(3).test(3));
  CHECK(flag.count() == 1);
  CHECK(flag.clear(3).none());
  CHECK(flag.set(4, false).none());
  CHECK(flag.set(5, true).test(5));
  CHECK(flag.reset().none());
}

TEST_CASE("any, none and count") {
  Permissions flag;
  CHECK(flag.none());
  CHECK_FALSE(flag.any());
  CHECK(flag.count() == 0);
  flag.set(1);
  CHECK(flag.any());
  CHECK_FALSE(flag.none());
  CHECK(flag.count() == 1);
  flag.set(2);
  CHECK(flag.count() == 2);
}

TEST_CASE("equality and inequality") {
  const Permissions left = Permissions::read | Permissions::write;
  const Permissions right = Permissions::write | Permissions::read;
  CHECK(left == right);
  CHECK_FALSE(left != right);
  CHECK(left != Permissions::read);
}

TEST_CASE("bits() exposes the underlying storage") {
  const Permissions flag = Permissions::read | Permissions::execute;
  const dojio::intern::Bitset<8>& raw = flag.bits();
  CHECK(raw.count() == 2);
  CHECK(raw.test(0));
  CHECK(raw.test(2));
}

TEST_CASE("converting an out-of-range named flag is a contract violation") {
  const dojio::FlagValue<Permissions> invalid(8);
  CHECK_THROWS_AS(static_cast<void>(static_cast<Permissions>(invalid)), std::logic_error);
}

TEST_CASE("out-of-range bits are a contract violation") {
  Permissions flag;
  CHECK_THROWS_AS(static_cast<void>(flag.test(8)), std::logic_error);
  CHECK_THROWS_AS(flag.set(8), std::logic_error);
  CHECK_THROWS_AS(flag.clear(8), std::logic_error);
  CHECK_THROWS_AS(static_cast<void>(flag.bits().test(8)), std::logic_error);
}

TEST_CASE("flag sets wider than one block span multiple bitset blocks") {
  const Wide wide = Wide::bit0 | Wide::bit31 | Wide::bit32 | Wide::bit63;
  CHECK(wide.count() == 4);
  CHECK(wide.test(0));
  CHECK(wide.test(31));
  CHECK(wide.test(32));
  CHECK(wide.test(63));
  CHECK_FALSE(wide.test(1));
  CHECK_FALSE(wide.test(30));
  CHECK_FALSE(wide.test(33));
  CHECK_FALSE(wide.test(62));
  CHECK((~Wide::bit0).count() == 63);
}
