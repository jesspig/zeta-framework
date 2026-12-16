#pragma once

// Event bus (IF-05, Events): named events with five dispatch modes,
// optional scope filtering, and per-listener exception isolation.
// Emitting an event has no logging side effect.
//
// Modes (defined return means present, not false and not null):
//   emit       sequential in registration order; collect return
//              values; a throwing listener is recorded and skipped.
//   serial     sequential; stops at the first defined return value
//              (exposed as EmitResult::value) or at the first throw.
//   parallel   every listener runs despite errors; errors aggregate.
//              (Execution is synchronous in C++; the observable
//              distinction from serial is all-run plus aggregation.)
//   bail       sequential; first defined return value wins and stops
//              (EmitResult::bailed). A throw also stops the chain.
//   waterfall  sequential chaining: each listener receives the current
//              payload and a next() that replaces it for the remaining
//              listeners exactly once; a second next() call is an
//              error. Listener return values do not short-circuit.
//              The result is the final payload.
//
// Scope: a listener registered with a non-empty scope runs only for
// emissions with the same scope. An empty listener scope matches any
// emission scope. In non-waterfall modes the supplied next() throws
// when called, surfacing as that listener's handler error.

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/framework/objects.hpp"

namespace zeta::framework {

enum class EmitMode { Emit, Parallel, Serial, Bail, Waterfall };

const char* emit_mode_name(EmitMode mode);

struct HandlerError {
  std::uint64_t token = 0;
  std::string message;
};

struct EmitResult {
  std::vector<Value> results;
  std::vector<HandlerError> errors;
  std::optional<Value> value;
  bool bailed = false;
  bool ok() const { return errors.empty(); }
};

class EventBus {
 public:
  using NextFn =
      std::function<std::optional<Value>(const Value& next_payload)>;
  using Handler = std::function<std::optional<Value>(
      const Value& payload, const NextFn& next)>;

  std::uint64_t on(std::string event, Handler handler, std::string scope = "");
  bool off(std::uint64_t token);

  EmitResult emit(const std::string& event, const Value& payload,
                  const std::string& scope = "");
  EmitResult parallel(const std::string& event, const Value& payload,
                      const std::string& scope = "");
  EmitResult serial(const std::string& event, const Value& payload,
                    const std::string& scope = "");
  EmitResult bail(const std::string& event, const Value& payload,
                  const std::string& scope = "");
  EmitResult waterfall(const std::string& event, const Value& payload,
                       const std::string& scope = "");
  EmitResult emit_mode(EmitMode mode, const std::string& event,
                       const Value& payload, const std::string& scope = "");

  std::size_t listener_count(const std::string& event) const;
  std::size_t total_listeners() const;

 private:
  struct Listener {
    std::uint64_t token = 0;
    std::string event;
    std::string scope;
    Handler handler;
  };
  std::vector<Listener> matched(const std::string& event,
                                const std::string& scope) const;

  mutable std::mutex mu_;
  std::vector<Listener> listeners_;
  std::uint64_t next_token_ = 1;
};

}  // namespace zeta::framework
