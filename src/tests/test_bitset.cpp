#include <doctest/doctest.h>

#include <cstddef>
#include <stdexcept>

#include <dojio/bitset.hpp>

namespace {

using dojio::intern::Bitset;

/// Bits 0, 3 and 7 set in an 8-bit set.
constexpr Bitset<8> make_sparse_bits() {
  Bitset<8> bits;
  bits.set(0);
  bits.set(3);
  bits.set(7);
  return bits;
}

/// Every bit of an 8-bit set.
constexpr Bitset<8> make_full_bits() {
  Bitset<8> bits;
  for (std::size_t index = 0; index < 8; ++index) {
    bits.set(index);
  }
  return bits;
}

/// Only bit 32 set in a 33-bit set (last block is partially used).
constexpr Bitset<33> make_high_bit() {
  Bitset<33> bits;
  bits.set(32);
  return bits;
}

/// Bit 0 cleared and bits 1..7 set once `flip()` has been applied.
constexpr Bitset<8> make_flipped_bits() {
  Bitset<8> bits;
  bits.set(0);
  bits.flip();
  return bits;
}

/// Every bit of a 3-bit set (last block is partially used).
constexpr Bitset<3> make_low_bits() {
  Bitset<3> bits;
  bits.flip();
  return bits;
}

/// `set`/`reset`/`flip` return the set, so they can be chained.
constexpr Bitset<8> make_chained_bits() {
  Bitset<8> bits;
  bits.set(0).set(1).reset(0).flip(2);
  return bits;
}

// ---------------------------------------------------------------------------
// compile-time checks
// ---------------------------------------------------------------------------

static_assert(Bitset<8>::size() == 8);
static_assert(Bitset<0>::size() == 0);
static_assert(Bitset<8>::bits_per_block == 32);
static_assert(Bitset<8>::num_blocks == 1);
static_assert(Bitset<33>::num_blocks == 2);

static_assert(make_sparse_bits().test(0));
static_assert(make_sparse_bits().test(3));
static_assert(make_sparse_bits().test(7));
static_assert(!make_sparse_bits().test(1));
static_assert(make_sparse_bits().count() == 3);
static_assert(make_sparse_bits().any());
static_assert(!make_sparse_bits().none());
static_assert(!make_sparse_bits().all());

static_assert(make_full_bits().all());
static_assert(make_full_bits().count() == 8);
static_assert((~make_full_bits()).none());
static_assert((~make_sparse_bits()).count() == 5);

static_assert(make_high_bit().count() == 1);
static_assert(make_high_bit().test(32));
static_assert((~make_high_bit()).count() == 32);
static_assert(!(~make_high_bit()).test(32));

static_assert(make_flipped_bits().count() == 7);
static_assert(!make_flipped_bits().test(0));
static_assert(make_flipped_bits().test(7));
static_assert(make_low_bits().all());
static_assert((~make_low_bits()).none());
static_assert(make_chained_bits().count() == 2);
static_assert(make_chained_bits().test(1));
static_assert(make_chained_bits().test(2));

static_assert((make_sparse_bits() | make_full_bits()) == make_full_bits());
static_assert((make_sparse_bits() & make_full_bits()) == make_sparse_bits());
static_assert((make_sparse_bits() ^ make_sparse_bits()).none());

} // namespace

TEST_CASE("Bitset default construction is empty") {
  const Bitset<8> bits;
  CHECK(bits.none());
  CHECK_FALSE(bits.any());
  CHECK(bits.count() == 0);
  CHECK_FALSE(bits.all());
}

TEST_CASE("Bitset set and test") {
  Bitset<8> bits;
  bits.set(0);
  bits.set(7);
  CHECK(bits.test(0));
  CHECK(bits.test(7));
  CHECK_FALSE(bits.test(1));
  bits.set(0, false);
  CHECK_FALSE(bits.test(0));
  bits.set(7, false);
  CHECK(bits.none());
}

TEST_CASE("Bitset reset clears every bit") {
  Bitset<8> bits;
  bits.set(1);
  bits.set(4);
  bits.reset();
  CHECK(bits.none());
}

TEST_CASE("Bitset reset clears a single bit") {
  Bitset<8> bits;
  bits.set(0).set(1).set(2);
  bits.reset(1);
  CHECK(bits.count() == 2);
  CHECK(bits.test(0));
  CHECK_FALSE(bits.test(1));
  CHECK(bits.test(2));
}

TEST_CASE("Bitset flip flips every bit") {
  Bitset<8> bits;
  bits.set(0);
  bits.flip();
  CHECK(bits.count() == 7);
  CHECK_FALSE(bits.test(0));
  CHECK(bits.test(1));
  bits.flip();
  CHECK(bits.count() == 1);
  CHECK(bits.test(0));
}

TEST_CASE("Bitset flip flips a single bit") {
  Bitset<8> bits;
  bits.flip(3);
  CHECK(bits.count() == 1);
  CHECK(bits.test(3));
  bits.flip(3);
  CHECK(bits.none());
}

TEST_CASE("Bitset flip leaves the bits past N cleared") {
  Bitset<3> bits;
  bits.flip();
  CHECK(bits.all());
  CHECK(bits.count() == 3);
  bits.flip();
  CHECK(bits.none());
}

TEST_CASE("Bitset mutators return the set for chaining") {
  Bitset<8> bits;
  bits.set(0).set(1).reset(0).flip(2);
  CHECK(bits.count() == 2);
  CHECK(bits.test(1));
  CHECK(bits.test(2));
}

TEST_CASE("Bitset any, none, all and count") {
  Bitset<8> bits;
  CHECK(bits.none());
  CHECK_FALSE(bits.all());
  bits.set(0);
  CHECK(bits.any());
  CHECK(bits.count() == 1);
  CHECK_FALSE(bits.all());
  for (std::size_t index = 0; index < 8; ++index) {
    bits.set(index);
  }
  CHECK(bits.all());
  CHECK(bits.count() == 8);
}

TEST_CASE("Bitset bitwise operators") {
  Bitset<8> left;
  left.set(0);
  left.set(2);
  Bitset<8> right;
  right.set(2);
  right.set(4);

  CHECK((left | right).count() == 3);
  CHECK((left & right).count() == 1);
  CHECK((left & right).test(2));
  CHECK((left ^ right).count() == 2);
  CHECK((left ^ right).test(0));
  CHECK((left ^ right).test(4));
}

TEST_CASE("Bitset operator~ leaves the bits past N cleared") {
  Bitset<3> bits;
  bits.set(0);
  bits.set(1);
  bits.set(2);
  CHECK(bits.all());

  const Bitset<3> flipped = ~bits;
  CHECK(flipped.none());
  CHECK(flipped.count() == 0);
}

TEST_CASE("Bitset compound assignment operators") {
  Bitset<8> left;
  left.set(0);
  Bitset<8> right;
  right.set(1);

  left |= right;
  CHECK(left.count() == 2);
  left &= right;
  CHECK(left == right);
  left ^= right;
  CHECK(left.none());
}

TEST_CASE("Bitset equality") {
  Bitset<8> left;
  Bitset<8> right;
  left.set(0);
  right.set(0);
  CHECK(left == right);
  right.set(1);
  CHECK(left != right);
}

TEST_CASE("Bitset out-of-range access is a contract violation") {
  Bitset<8> bits;
  CHECK_THROWS_AS(static_cast<void>(bits.test(8)), std::logic_error);
  CHECK_THROWS_AS(bits.set(8), std::logic_error);
  CHECK_THROWS_AS(bits.reset(8), std::logic_error);
  CHECK_THROWS_AS(bits.flip(8), std::logic_error);
}

TEST_CASE("Bitset spans multiple blocks") {
  Bitset<64> bits;
  bits.set(0);
  bits.set(31);
  bits.set(32);
  bits.set(63);
  CHECK(bits.count() == 4);
  CHECK(bits.test(31));
  CHECK(bits.test(32));
  CHECK(bits.test(63));
  CHECK_FALSE(bits.test(30));
}

TEST_CASE("Bitset<0> is a valid empty set") {
  const Bitset<0> bits;
  CHECK(bits.none());
  CHECK_FALSE(bits.any());
  CHECK(bits.count() == 0);
  CHECK(bits.all());
  CHECK((~bits).none());
}
