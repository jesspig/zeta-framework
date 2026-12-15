#include "test_framework.hpp"

#include "sha256.hpp"

using zeta::framework::detail::sha256_hex;

int main() {
  // Standard FIPS 180-4 example vectors.
  CHECK_EQ(sha256_hex(""),
           std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  CHECK_EQ(sha256_hex("abc"),
           std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  CHECK_EQ(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
           std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
  const std::string million_a(1000000, 'a');
  CHECK_EQ(sha256_hex(million_a),
           std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
  // Embedded NUL bytes are part of the input, not terminators.
  const std::string with_nul("a\0b", 3);
  CHECK(sha256_hex(with_nul) != sha256_hex("a"));
  CHECK_EQ(sha256_hex(with_nul).size(), std::size_t{64});
  return zftest::finish();
}
