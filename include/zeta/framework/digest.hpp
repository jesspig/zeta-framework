#pragma once

// Public SHA-256 hex helper (FIPS 180-4), used by embedders for
// extension digest computation. The implementation lives in the
// internal translation unit shared with the loader digest gate.

#include <string>
#include <string_view>

namespace zeta::framework {

std::string sha256_hex(std::string_view data);

}  // namespace zeta::framework
