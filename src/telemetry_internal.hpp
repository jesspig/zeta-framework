#pragma once

#include "zeta/framework/observability.hpp"
#include <chrono>
#include <random>

namespace zeta::framework::detail {
inline std::string random_hex(std::size_t bytes) {
  static thread_local std::random_device source;
  constexpr auto digits = "0123456789abcdef";
  std::string result(bytes * 2, '0');
  do {
    for (auto& c : result) c = digits[source() & 15];
  } while (result.find_first_not_of('0') == result.npos);
  return result;
}

inline std::string nano_clock() {
  using namespace std::chrono;
  static const auto origin = system_clock::now().time_since_epoch() - steady_clock::now().time_since_epoch();
  return std::to_string(duration_cast<nanoseconds>(origin + steady_clock::now().time_since_epoch()).count());
}
}  // namespace zeta::framework::detail
