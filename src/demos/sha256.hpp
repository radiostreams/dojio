// sha256.hpp: header-only, constexpr SHA-256 (FIPS 180-4).
//
// The whole implementation is constexpr: a digest can be computed at compile time
//
//   constexpr sha256::Digest digest = sha256::hash(std::string_view{"abc"});
//   static_assert(sha256::equals(sha256::to_hex(digest), "ba7816bf..."));
//
// and, at run time, the streaming Sha256 state is a plain value that can be copied
// across threads (see async_sha256.cpp, which copies the running state into every chunk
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
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#if defined(__aarch64__) && defined(__linux__) && (defined(__GNUC__) || defined(__clang__)) &&                         \
    defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#include <arm_neon.h>
#include <asm/hwcap.h>
#include <sys/auxv.h>
#define DOJIO_SHA256_HAS_AARCH64_CRYPTO 1
#else
#define DOJIO_SHA256_HAS_AARCH64_CRYPTO 0
#endif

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

#if DOJIO_SHA256_HAS_AARCH64_CRYPTO

/// Runtime probe for ARMv8 SHA-2 crypto instructions (cached once per process).
[[nodiscard]] inline bool has_aarch64_sha2() noexcept {
#if defined(__ARM_FEATURE_SHA2)
  return true;
#else
  static const bool supported = (::getauxval(AT_HWCAP) & HWCAP_SHA2) != 0UL;
  return supported;
#endif
}

/// Four hardware SHA-256 rounds on ARMv8 with a preloaded round-constant vector.
__attribute__((target("+crypto"), always_inline)) inline void
aarch64_sha2_round4(uint32x4_t& abcd, uint32x4_t& efgh, uint32x4_t msg, uint32x4_t k_vec) noexcept {
  const uint32x4_t tmp = vaddq_u32(msg, k_vec);
  const uint32x4_t prev_abcd = abcd;
  abcd = vsha256hq_u32(abcd, efgh, tmp);
  efgh = vsha256h2q_u32(efgh, prev_abcd, tmp);
}

/// Hardware-accelerated ARMv8 SHA-256 multi-block compression. Processes `block_count`
/// contiguous 64-byte blocks with the running state and all 16 round-constant vectors
/// kept in NEON registers across the loop.
__attribute__((target("+crypto"))) inline void
compress_blocks_aarch64_sha2(std::array<std::uint32_t, state_words>& state, const std::byte* data,
                             std::uint64_t block_count) noexcept {
  uint32x4_t state_abcd = vld1q_u32(state.data());
  uint32x4_t state_efgh = vld1q_u32(state.data() + 4);

  const uint32x4_t k00 = vld1q_u32(round_constants.data() + 0);
  const uint32x4_t k04 = vld1q_u32(round_constants.data() + 4);
  const uint32x4_t k08 = vld1q_u32(round_constants.data() + 8);
  const uint32x4_t k12 = vld1q_u32(round_constants.data() + 12);
  const uint32x4_t k16 = vld1q_u32(round_constants.data() + 16);
  const uint32x4_t k20 = vld1q_u32(round_constants.data() + 20);
  const uint32x4_t k24 = vld1q_u32(round_constants.data() + 24);
  const uint32x4_t k28 = vld1q_u32(round_constants.data() + 28);
  const uint32x4_t k32 = vld1q_u32(round_constants.data() + 32);
  const uint32x4_t k36 = vld1q_u32(round_constants.data() + 36);
  const uint32x4_t k40 = vld1q_u32(round_constants.data() + 40);
  const uint32x4_t k44 = vld1q_u32(round_constants.data() + 44);
  const uint32x4_t k48 = vld1q_u32(round_constants.data() + 48);
  const uint32x4_t k52 = vld1q_u32(round_constants.data() + 52);
  const uint32x4_t k56 = vld1q_u32(round_constants.data() + 56);
  const uint32x4_t k60 = vld1q_u32(round_constants.data() + 60);

  const auto* bytes = reinterpret_cast<const std::uint8_t*>(data);

  for (std::uint64_t block = 0; block < block_count; ++block) {
    uint32x4_t abcd = state_abcd;
    uint32x4_t efgh = state_efgh;

    uint32x4_t msg0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(bytes + 0)));
    uint32x4_t msg1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(bytes + 16)));
    uint32x4_t msg2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(bytes + 32)));
    uint32x4_t msg3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(bytes + 48)));
    bytes += block_size;

    // Interleave message schedule updates with the 4-round compression steps so the
    // SHA-2 execution units stay pipelined without stalls.
    uint32x4_t tmp0 = vaddq_u32(msg0, k00);
    uint32x4_t tmp1 = vaddq_u32(msg1, k04);
    msg0 = vsha256su0q_u32(msg0, msg1);
    uint32x4_t prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp0);
    efgh = vsha256h2q_u32(efgh, prev, tmp0);
    msg0 = vsha256su1q_u32(msg0, msg2, msg3);

    uint32x4_t tmp2 = vaddq_u32(msg2, k08);
    msg1 = vsha256su0q_u32(msg1, msg2);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp1);
    efgh = vsha256h2q_u32(efgh, prev, tmp1);
    msg1 = vsha256su1q_u32(msg1, msg3, msg0);

    uint32x4_t tmp3 = vaddq_u32(msg3, k12);
    msg2 = vsha256su0q_u32(msg2, msg3);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp2);
    efgh = vsha256h2q_u32(efgh, prev, tmp2);
    msg2 = vsha256su1q_u32(msg2, msg0, msg1);

    tmp0 = vaddq_u32(msg0, k16);
    msg3 = vsha256su0q_u32(msg3, msg0);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp3);
    efgh = vsha256h2q_u32(efgh, prev, tmp3);
    msg3 = vsha256su1q_u32(msg3, msg1, msg2);

    // Rounds 16..31 + schedule 32..47
    tmp1 = vaddq_u32(msg1, k20);
    msg0 = vsha256su0q_u32(msg0, msg1);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp0);
    efgh = vsha256h2q_u32(efgh, prev, tmp0);
    msg0 = vsha256su1q_u32(msg0, msg2, msg3);

    tmp2 = vaddq_u32(msg2, k24);
    msg1 = vsha256su0q_u32(msg1, msg2);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp1);
    efgh = vsha256h2q_u32(efgh, prev, tmp1);
    msg1 = vsha256su1q_u32(msg1, msg3, msg0);

    tmp3 = vaddq_u32(msg3, k28);
    msg2 = vsha256su0q_u32(msg2, msg3);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp2);
    efgh = vsha256h2q_u32(efgh, prev, tmp2);
    msg2 = vsha256su1q_u32(msg2, msg0, msg1);

    tmp0 = vaddq_u32(msg0, k32);
    msg3 = vsha256su0q_u32(msg3, msg0);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp3);
    efgh = vsha256h2q_u32(efgh, prev, tmp3);
    msg3 = vsha256su1q_u32(msg3, msg1, msg2);

    // Rounds 32..47 + schedule 48..63
    tmp1 = vaddq_u32(msg1, k36);
    msg0 = vsha256su0q_u32(msg0, msg1);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp0);
    efgh = vsha256h2q_u32(efgh, prev, tmp0);
    msg0 = vsha256su1q_u32(msg0, msg2, msg3);

    tmp2 = vaddq_u32(msg2, k40);
    msg1 = vsha256su0q_u32(msg1, msg2);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp1);
    efgh = vsha256h2q_u32(efgh, prev, tmp1);
    msg1 = vsha256su1q_u32(msg1, msg3, msg0);

    tmp3 = vaddq_u32(msg3, k44);
    msg2 = vsha256su0q_u32(msg2, msg3);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp2);
    efgh = vsha256h2q_u32(efgh, prev, tmp2);
    msg2 = vsha256su1q_u32(msg2, msg0, msg1);

    msg3 = vsha256su0q_u32(msg3, msg0);
    prev = abcd;
    abcd = vsha256hq_u32(abcd, efgh, tmp3);
    efgh = vsha256h2q_u32(efgh, prev, tmp3);
    msg3 = vsha256su1q_u32(msg3, msg1, msg2);

    // Rounds 48..63
    aarch64_sha2_round4(abcd, efgh, msg0, k48);
    aarch64_sha2_round4(abcd, efgh, msg1, k52);
    aarch64_sha2_round4(abcd, efgh, msg2, k56);
    aarch64_sha2_round4(abcd, efgh, msg3, k60);

    state_abcd = vaddq_u32(state_abcd, abcd);
    state_efgh = vaddq_u32(state_efgh, efgh);
  }

  vst1q_u32(state.data(), state_abcd);
  vst1q_u32(state.data() + 4, state_efgh);
}

#endif // DOJIO_SHA256_HAS_AARCH64_CRYPTO

} // namespace detail

/// Streaming SHA-256 state.
///
/// A plain value type: it has no indirection and can be copied freely (the demo copies
/// the running state into every chunk task and back, so a file can be hashed chunk by
/// chunk without keeping one context alive across threads).
///
/// Intended for non-secret integrity checksumming: the internal buffer and state are not
/// explicitly wiped on destruction. Per FIPS 180-4, the total message length must stay
/// strictly below 2^61 bytes (2^64 bits).
class Sha256 {
public:
  /// Maximum FIPS 180-4 message length in bytes (2^61 - 1; bit length fits in uint64_t).
  static constexpr std::uint64_t max_bytes = (std::uint64_t{1} << 61U) - 1U;

  constexpr Sha256() noexcept = default;

  /// Hashes the next bytes of the stream.
  /// Precondition: total_bytes + data.size() <= max_bytes.
  constexpr void update(std::span<const std::byte> data) noexcept {
    total_bytes_ += static_cast<std::uint64_t>(data.size());
    std::size_t offset = 0;
    if (block_len_ != 0) {
      const std::size_t take = std::min<std::size_t>(block_size - block_len_, data.size());
      std::copy_n(data.data(), take, block_.data() + block_len_);
      block_len_ += static_cast<std::uint32_t>(take);
      offset += take;
      if (block_len_ == block_size) {
        compress_blocks(block_.data(), 1);
        block_len_ = 0;
      }
    }
    const std::size_t remaining = data.size() - offset;
    const std::uint64_t full_blocks = static_cast<std::uint64_t>(remaining / block_size);
    if (full_blocks > 0) {
      compress_blocks(data.data() + offset, full_blocks);
      offset += static_cast<std::size_t>(full_blocks) * block_size;
    }
    if (offset < data.size()) {
      std::copy_n(data.data() + offset, data.size() - offset, block_.data());
      block_len_ = static_cast<std::uint32_t>(data.size() - offset);
    }
  }

  /// Hashes the next bytes of a text (each char is one byte). Uses block batching and
  /// hardware acceleration at runtime while staying constexpr at compile time.
  constexpr void update(std::string_view text) noexcept {
    if (!std::is_constant_evaluated()) {
      update(std::as_bytes(std::span<const char>{text.data(), text.size()}));
      return;
    }
    for (const char character : text) {
      const std::byte value = static_cast<std::byte>(static_cast<unsigned char>(character));
      update(std::span<const std::byte>{&value, 1});
    }
  }

  /// Pads a local copy of the stream and returns the 32-byte digest without mutating
  /// the running state, so finalize() is idempotent and intermediate digests are safe.
  [[nodiscard]] constexpr Digest finalize() const noexcept {
    Sha256 copy = *this;
    const std::uint64_t bit_length = copy.total_bytes_ * 8U;
    copy.block_[copy.block_len_] = std::byte{0x80};
    copy.block_len_ += 1;
    if (copy.block_len_ > block_size - sizeof(std::uint64_t)) {
      std::fill(copy.block_.begin() + copy.block_len_, copy.block_.end(), std::byte{0x00});
      copy.compress_blocks(copy.block_.data(), 1);
      copy.block_len_ = 0;
    }
    std::fill(copy.block_.begin() + copy.block_len_, copy.block_.begin() + (block_size - sizeof(std::uint64_t)),
              std::byte{0x00});
    for (std::size_t index = 0; index < sizeof(std::uint64_t); ++index) {
      copy.block_[(block_size - sizeof(std::uint64_t)) + index] =
          static_cast<std::byte>((bit_length >> (56U - (8U * index))) & 0xFFU);
    }
    copy.compress_blocks(copy.block_.data(), 1);

    Digest digest{};
    for (std::size_t word = 0; word < copy.state_.size(); ++word) {
      for (std::size_t byte = 0; byte < sizeof(std::uint32_t); ++byte) {
        digest[(word * sizeof(std::uint32_t)) + byte] =
            static_cast<std::byte>((copy.state_[word] >> (24U - (8U * byte))) & 0xFFU);
      }
    }
    return digest;
  }

private:
  /// Compresses `block_count` contiguous 64-byte blocks into the running state,
  /// dispatching to hardware SHA-2 instructions at runtime when available while staying
  /// constexpr at compile time.
  constexpr void compress_blocks(const std::byte* data, std::uint64_t block_count) noexcept {
#if DOJIO_SHA256_HAS_AARCH64_CRYPTO
    if (!std::is_constant_evaluated() && detail::has_aarch64_sha2()) {
      detail::compress_blocks_aarch64_sha2(state_, data, block_count);
      return;
    }
#endif
    for (std::uint64_t block = 0; block < block_count; ++block) {
      compress(data + (static_cast<std::size_t>(block) * block_size));
    }
  }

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
      const std::uint32_t s0 =
          std::rotr(words[index - 15], 7) ^ std::rotr(words[index - 15], 18) ^ (words[index - 15] >> 3U);
      const std::uint32_t s1 =
          std::rotr(words[index - 2], 17) ^ std::rotr(words[index - 2], 19) ^ (words[index - 2] >> 10U);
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
      const std::uint32_t s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
      const std::uint32_t choose = (e & f) ^ (~e & g);
      const std::uint32_t temp1 = h + s1 + choose + detail::round_constants[index] + words[index];
      const std::uint32_t s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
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

/// Compares a formatted digest with the expected lowercase hexadecimal text in constant time.
[[nodiscard]] constexpr bool equals(const Hex& hex, std::string_view expected) noexcept {
  if (expected.size() != hex.size()) {
    return false;
  }
  std::uint32_t diff = 0U;
  for (std::size_t index = 0; index < hex.size(); ++index) {
    diff |= static_cast<std::uint32_t>(static_cast<unsigned char>(hex[index])) ^
            static_cast<std::uint32_t>(static_cast<unsigned char>(expected[index]));
  }
  return diff == 0U;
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

/// Hashes `bytes` in two updates split at `split`, to pin the streaming block boundary.
template <std::size_t N>
[[nodiscard]] constexpr Digest hash_split(const std::array<std::byte, N>& bytes, std::size_t split) noexcept {
  const std::size_t clamped = split <= N ? split : N;
  Sha256 context;
  context.update(std::span<const std::byte>{bytes.data(), clamped});
  context.update(std::span<const std::byte>{bytes.data() + clamped, N - clamped});
  return context.finalize();
}

} // namespace detail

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
static_assert(detail::hash_split(k_two_block_bytes, 55) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (55)");
static_assert(detail::hash_split(k_two_block_bytes, 56) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (56)");
static_assert(detail::hash_split(k_two_block_bytes, 63) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (63)");
static_assert(detail::hash_split(k_two_block_bytes, 64) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (64)");
static_assert(detail::hash_split(k_two_block_bytes, 65) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (65)");
static_assert(detail::hash_split(k_two_block_bytes, 111) == hash(std::span<const std::byte>{k_two_block_bytes}),
              "streaming SHA-256 must not depend on the update split (111)");

} // namespace sha256
