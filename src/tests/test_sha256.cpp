#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "../demos/sha256.hpp"

namespace {

[[nodiscard]] std::string hex_string(const sha256::Digest& digest) {
  const sha256::Hex hex = sha256::to_hex(digest);
  return std::string{hex.data(), hex.size()};
}

} // namespace

TEST_CASE("SHA-256 matches FIPS 180-4 test vectors at runtime") {
  CHECK(hex_string(sha256::hash("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(hex_string(sha256::hash("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(hex_string(sha256::hash("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

  // FIPS 180-4 1,000,000 x 'a' vector (exercises multi-block hardware acceleration path)
  const std::string million_a(1000000U, 'a');
  CHECK(hex_string(sha256::hash(million_a)) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST_CASE("SHA-256 streaming matches one-shot and finalize is idempotent") {
  const std::string payload(5000U, 'z');
  const sha256::Digest oneshot = sha256::hash(payload);

  sha256::Sha256 streamed;
  for (std::size_t offset = 0; offset < payload.size(); offset += 73U) {
    const std::size_t len = (offset + 73U <= payload.size()) ? 73U : (payload.size() - offset);
    streamed.update(std::string_view{payload.data() + offset, len});
  }
  const sha256::Digest first = streamed.finalize();
  const sha256::Digest second = streamed.finalize();

  CHECK(first == oneshot);
  CHECK(second == oneshot);
  CHECK(sha256::equals(sha256::to_hex(first), hex_string(oneshot)));
  CHECK(sha256::equals(sha256::to_hex(second), hex_string(oneshot)));

  sha256::Digest mutated = first;
  mutated[31] ^= std::byte{0x01};
  CHECK_FALSE(sha256::equals(sha256::to_hex(mutated), hex_string(oneshot)));
  CHECK_FALSE(sha256::equals(sha256::to_hex(first), "short"));
}
