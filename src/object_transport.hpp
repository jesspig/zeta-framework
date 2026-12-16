#pragma once
#include <cstdint>
#include <functional>
#include <string>
namespace zeta::framework::objects {
using Transport = std::function<std::string(int, const std::string&)>;
Transport pipe_transport();
Transport websocket_transport(std::uint16_t);
}  // namespace zeta::framework::objects
