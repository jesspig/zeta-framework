#pragma once

// Internal SHA-256 (FIPS 180-4) used for library digest checks and
// backup integrity. Not part of the public surface.

#include <string>
#include <string_view>

namespace zeta::framework::detail {

std::string sha256_hex(std::string_view data);

}  // namespace zeta::framework::detail
