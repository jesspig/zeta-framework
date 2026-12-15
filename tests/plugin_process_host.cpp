#include <cstdio>
#include <iostream>
#include <string>

#include "zeta/runtime/json.hpp"

// Test runner honoring the supervisor frame protocol:
//   {"method":"ping"}              -> {"result":"pong"}
//   {"method":"echo","params":X}   -> {"result":X}
//   {"method":"crash"}             -> exit(42) immediately (fault injection)
//   {"method":"shutdown"}          -> {"result":"bye"} then exit 0
//   anything else                  -> {"error":"unknown method: ..."}

namespace {

void respond(const zeta::runtime::Value& value) {
  auto text = zeta::runtime::serialize_json(value);
  if (text.ok()) {
    std::fputs(text.text->c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
  }
}

}  // namespace

int main() {
  std::string line;
  while (std::getline(std::cin, line)) {
    if (line.empty()) continue;
    auto parsed = zeta::runtime::parse_json(line);
    if (!parsed.ok() || !parsed.value->is_object()) {
      respond(zeta::runtime::Value::object(
          {{"error", zeta::runtime::Value::string("bad frame")}}));
      continue;
    }
    const auto* method_value = parsed.value->find("method");
    const std::string method =
        method_value != nullptr && method_value->is_string()
            ? *method_value->as_string()
            : "";
    if (method == "ping") {
      respond(zeta::runtime::Value::object(
          {{"result", zeta::runtime::Value::string("pong")}}));
    } else if (method == "echo") {
      const auto* params = parsed.value->find("params");
      respond(zeta::runtime::Value::object(
          {{"result", params != nullptr ? *params : zeta::runtime::Value::null()}}));
    } else if (method == "crash") {
      std::fflush(stdout);
      return 42;
    } else if (method == "shutdown") {
      respond(zeta::runtime::Value::object(
          {{"result", zeta::runtime::Value::string("bye")}}));
      return 0;
    } else {
      respond(zeta::runtime::Value::object(
          {{"error", zeta::runtime::Value::string("unknown method: " + method)}}));
    }
  }
  return 0;
}
