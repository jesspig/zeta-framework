#include "zeta/framework/digest.hpp"

#include "sha256.hpp"

namespace zeta::framework {

std::string sha256_hex(std::string_view data) {
  return detail::sha256_hex(data);
}

}  // namespace zeta::framework
