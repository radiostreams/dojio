// sha256.hpp: header-only, constexpr SHA-256 (FIPS 180-4).
//
// The whole implementation is constexpr: a digest can be computed at compile time
//
//   constexpr sha256::Digest digest = sha256::hash(std::string_view{"abc"});
//   static_assert(sha256::equals(sha256::to_hex(digest), "ba7816bf..."));
//
// and, at run time, the streaming Sha256 state is a plain value that can be copied
// across threads (see demo_sha256.cpp, which copies the running state into every chunk
// task and back). It has no dependency on the rest of the demo and no dependency
// beyond the standard library.
//
// usage:
//   sha256::Sha256 context;
//   context.update(std::span<const std::byte>{data, size});
//   const sha256::Digest digest = context.finalize();
//
//   const sha256::Digest one_shot = sha256::hash(std::span<const std::byte>{data, size});
//   const sha256::Hex    hex      = sha256::to_hex(one_shot);

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace sha256 {

/// Size of a SHA-256 digest in bytes.
inline constexpr std::size_t digest_size = 32;
/// Size of a SHA-256 compression block in bytes.
inline constexpr std::size_t block_size = 64;
/// Number of 32-bit words of a SHA-256 digest / state.
inline constexpr std::size_t state_words = 8;
/// Number of characters of a lowercase hexadecimal digest.
inline constexpr std::size_t hex_size = digest_size * 2;

/// A 32-byte SHA-256 digest.
using Digest = std::array<std::byte, digest_size>;
/// A 64-character lowercase hexadecimal digest.
using Hex = std::array<char, hex_size>;

namespace detail {

/// Rotates a 32-bit word right by count bits (1 <= count < 32).
[[nodiscard]] constexpr std::uint32_t rotate_right(std::uint32_t value, std::uint32_t count) noexcept {
  return (value >> count) | (value << (32U - count));
}

/// The 64 SHA-256 round constants (FIPS 180-4 section 4.2.2).
inline constexpr std::array<std::uint32_t, 64> round_constants{
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

/// The 8 SHA-256 initial state words (FIPS 180-4 section 5.3.3).
inline constexpr std::array<std::uint32_t, state_words> initial_state{
    0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};

} // namespace detail

/// Streaming SHA-256 state.
///
/// A plain value type: it has no indirection and can be copied freely (the demo copies
/// the running state into every chunk task and back, so a file can be hashed chunk by
/// chunk without keeping one context alive across threads).
class Sha256 {
public:
  constexpr Sha256() noexcept = default;

  /// Hashes the next bytes of the stream.
  constexpr void update(std::span<const std::byte> data) noexcept {
    total_bytes_ += static_cast<std::uint64_t>(data.size());
    std::size_t offset = 0;
    if (block_len_ != 0) {
      const std::size_t take = std::min<std::size_t>(block_size - block_len_, data.size());
      std::copy_n(data.data(), take, block_.data() + block_len_);
      block_len_ += static_cast<std::uint32_t>(take);
      offset += take;
      if (block_len_ == block_size) {
        compress(block_.data());
        block_len_ = 0;
      }
    }
    while (offset + block_size <= data.size()) {
      compress(data.data() + offset);
      offset += block_size;
    }
    if (offset < data.size()) {
      std::copy_n(data.data() + offset, data.size() - offset, block_.data());
      block_len_ = static_cast<std::uint32_t>(data.size() - offset);
    }
  }

  /// Hashes the next bytes of a text (each char is one byte). Kept as a convenience for
  /// compile-time use: unlike the span overload, it cannot reinterpret the chars, so it
  /// feeds the stream one byte at a time.
  constexpr void update(std::string_view text) noexcept {
    for (const char character : text) {
      const std::byte value = static_cast<std::byte>(static_cast<unsigned char>(character));
      update(std::span<const std::byte>{&value, 1});
    }
  }

  /// Pads the stream and returns the 32-byte digest. The state must not be updated
  /// afterwards.
  [[nodiscard]] constexpr Digest finalize() noexcept {
    const std::uint64_t bit_length = total_bytes_ * 8U;
    block_[block_len_] = std::byte{0x80};
    block_len_ += 1;
    if (block_len_ > block_size - sizeof(std::uint64_t)) {
      std::fill(block_.begin() + block_len_, block_.end(), std::byte{0x00});
      compress(block_.data());
      block_len_ = 0;
    }
    std::fill(block_.begin() + block_len_, block_.begin() + (block_size - sizeof(std::uint64_t)), std::byte{0x00});
    for (std::size_t index = 0; index < sizeof(std::uint64_t); ++index) {
      block_[(block_size - sizeof(std::uint64_t)) + index] =
          static_cast<std::byte>((bit_length >> (56U - (8U * index))) & 0xFFU);
    }
    compress(block_.data());
    block_len_ = 0;

    Digest digest{};
    for (std::size_t word = 0; word < state_.size(); ++word) {
      for (std::size_t byte = 0; byte < sizeof(std::uint32_t); ++byte) {
        digest[(word * sizeof(std::uint32_t)) + byte] =
            static_cast<std::byte>((state_[word] >> (24U - (8U * byte))) & 0xFFU);
      }
    }
    return digest;
  }

private:
  /// Compresses one 64-byte block into the running state.
  constexpr void compress(const std::byte* block) noexcept {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t index = 0; index < 16; ++index) {
      words[index] = (static_cast<std::uint32_t>(block[(index * 4U) + 0U]) << 24U) |
                     (static_cast<std::uint32_t>(block[(index * 4U) + 1U]) << 16U) |
                     (static_cast<std::uint32_t>(block[(index * 4U) + 2U]) << 8U) |
                     static_cast<std::uint32_t>(block[(index * 4U) + 3U]);
    }
    for (std::size_t index = 16; index < words.size(); ++index) {
      const std::uint32_t s0 = detail::rotate_right(words[index - 15], 7U) ^
                               detail::rotate_right(words[index - 15], 18U) ^ (words[index - 15] >> 3U);
      const std::uint32_t s1 = detail::rotate_right(words[index - 2], 17U) ^
                               detail::rotate_right(words[index - 2], 19U) ^ (words[index - 2] >> 10U);
      words[index] = words[index - 16] + s0 + words[index - 7] + s1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];
    for (std::size_t index = 0; index < detail::round_constants.size(); ++index) {
      const std::uint32_t s1 =
          detail::rotate_right(e, 6U) ^ detail::rotate_right(e, 11U) ^ detail::rotate_right(e, 25U);
      const std::uint32_t choose = (e & f) ^ (~e & g);
      const std::uint32_t temp1 = h + s1 + choose + detail::round_constants[index] + words[index];
      const std::uint32_t s0 =
          detail::rotate_right(a, 2U) ^ detail::rotate_right(a, 13U) ^ detail::rotate_right(a, 22U);
      const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = s0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
  }

  std::array<std::uint32_t, state_words> state_ = detail::initial_state;
  std::array<std::byte, block_size> block_{};
  std::uint32_t block_len_ = 0;
  std::uint64_t total_bytes_ = 0;
};

/// One-shot SHA-256 over a byte range.
[[nodiscard]] constexpr Digest hash(std::span<const std::byte> data) noexcept {
  Sha256 context;
  context.update(data);
  return context.finalize();
}

/// One-shot SHA-256 over a text (each char is one byte).
[[nodiscard]] constexpr Digest hash(std::string_view text) noexcept {
  Sha256 context;
  context.update(text);
  return context.finalize();
}

/// Formats a digest as 64 lowercase hexadecimal characters.
[[nodiscard]] constexpr Hex to_hex(const Digest& digest) noexcept {
  constexpr std::string_view k_hex_digits{"0123456789abcdef"};
  Hex hex{};
  for (std::size_t index = 0; index < digest.size(); ++index) {
    const std::uint32_t value = static_cast<std::uint32_t>(digest[index]);
    hex[(index * 2U) + 0U] = k_hex_digits[(value >> 4U) & 0x0FU];
    hex[(index * 2U) + 1U] = k_hex_digits[value & 0x0FU];
  }
  return hex;
}

/// Compares a formatted digest with the expected lowercase hexadecimal text.
[[nodiscard]] constexpr bool equals(const Hex& hex, std::string_view expected) noexcept {
  if (expected.size() != hex.size()) {
    return false;
  }
  for (std::size_t index = 0; index < hex.size(); ++index) {
    if (hex[index] != expected[index]) {
      return false;
    }
  }
  return true;
}

/// Convenience run-time helper: the digest as a std::string.
[[nodiscard]] inline std::string to_string(const Digest& digest) {
  const Hex hex = to_hex(digest);
  return std::string{hex.data(), hex.size()};
}

// The header self-checks its constexpr implementation against the FIPS 180-4 test
// vectors, so a digest can be trusted at compile time (and a regression breaks the
// build instead of the demo output).
namespace detail {

/// Copies a fixed text into bytes at compile time, so the span update path can be
/// exercised in a constant expression (the std::string_view overload feeds one byte at a
/// time).
template <std::size_t N> [[nodiscard]] constexpr std::array<std::byte, N> to_bytes(std::string_view text) noexcept {
  std::array<std::byte, N> bytes{};
  for (std::size_t index = 0; index < N; ++index) {
    bytes[index] = static_cast<std::byte>(static_cast<unsigned char>(text[index]));
  }
  return bytes;
}

} // namespace detail

/// Hashes `bytes` in two updates split at `split`, to pin the streaming block boundary.
template <std::size_t N>
[[nodiscard]] constexpr Digest hash_split(const std::array<std::byte, N>& bytes, std::size_t split) noexcept {
  Sha256 context;
  context.update(std::span<const std::byte>{bytes.data(), split});
  context.update(std::span<const std::byte>{bytes.data() + split, N - split});
  return context.finalize();
}

static_assert(equals(to_hex(hash(std::string_view{""})),
                     "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),
              "SHA-256 of the empty input must match FIPS 180-4");
static_assert(equals(to_hex(hash(std::string_view{"abc"})),
                     "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
              "SHA-256 of \"abc\" must match FIPS 180-4");
static_assert(equals(to_hex(hash(std::string_view{"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"})),
                     "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"),
              "SHA-256 of the 56-byte FIPS 180-4 vector must match (it crosses the padding block boundary)");

// The 112-byte two-block vector, hashed through the span path and split at every block
// boundary, must agree with the one-shot digest: this pins the streaming state machine.
inline constexpr std::string_view k_two_block_vector =
    "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
inline constexpr auto k_two_block_bytes = detail::to_bytes<k_two_block_vector.size()>(k_two_block_vector);
static_assert(equals(to_hex(hash(std::span<const std::byte>{k_two_block_bytes})),
                     "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"),
              "SHA-256 of the two-block FIPS 180-4 vector must match");
static_assert(hash_split(k_two_block_bytes, 55) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (55)");
static_assert(hash_split(k_two_block_bytes, 56) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (56)");
static_assert(hash_split(k_two_block_bytes, 63) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (63)");
static_assert(hash_split(k_two_block_bytes, 64) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (64)");
static_assert(hash_split(k_two_block_bytes, 65) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (65)");
static_assert(hash_split(k_two_block_bytes, 111) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (111)");

} // namespace sha256
