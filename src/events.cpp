#include "zeta/framework/events.hpp"

#include <stdexcept>
#include <utility>

namespace zeta::framework {
namespace {

struct InvokeOutcome {
  bool threw = false;
  std::optional<Value> value;
  std::string error;
};

InvokeOutcome invoke_handler(const EventBus::Handler& handler,
                             const Value& payload,
                             const EventBus::NextFn& next) {
  try {
    return InvokeOutcome{false, handler(payload, next), ""};
  } catch (const std::exception& error) {
    return InvokeOutcome{true, std::nullopt, error.what()};
  } catch (...) {
    return InvokeOutcome{true, std::nullopt, "unknown exception"};
  }
}

EventBus::NextFn invalid_next() {
  return [](const Value&) -> std::optional<Value> {
    throw std::runtime_error(
        "next() is only available in waterfall mode");
  };
}

// A defined return in the TS dispatchers is any value except false,
// null and undefined; C++ represents a present optional as defined
// unless it holds boolean false or null.
bool is_defined(const std::optional<Value>& value) {
  if (!value.has_value()) return false;
  if (value->is_null()) return false;
  if (const auto flag = value->as_bool()) return *flag;
  return true;
}

}  // namespace

const char* emit_mode_name(EmitMode mode) {
  switch (mode) {
    case EmitMode::Emit: return "emit";
    case EmitMode::Parallel: return "parallel";
    case EmitMode::Serial: return "serial";
    case EmitMode::Bail: return "bail";
    case EmitMode::Waterfall: return "waterfall";
  }
  return "unknown";
}

std::uint64_t EventBus::on(std::string event, Handler handler,
                           std::string scope) {
  const std::lock_guard<std::mutex> lock(mu_);
  const std::uint64_t token = next_token_++;
  listeners_.push_back(
      Listener{token, std::move(event), std::move(scope), std::move(handler)});
  return token;
}

bool EventBus::off(std::uint64_t token) {
  const std::lock_guard<std::mutex> lock(mu_);
  for (auto it = listeners_.begin(); it != listeners_.end(); ++it) {
    if (it->token == token) {
      listeners_.erase(it);
      return true;
    }
  }
  return false;
}

std::vector<EventBus::Listener> EventBus::matched(
    const std::string& event, const std::string& scope) const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<Listener> out;
  for (const auto& listener : listeners_) {
    if (listener.event != event) continue;
    if (!listener.scope.empty() && listener.scope != scope) continue;
    out.push_back(listener);
  }
  return out;
}

EmitResult EventBus::emit_mode(EmitMode mode, const std::string& event,
                               const Value& payload,
                               const std::string& scope) {
  const std::vector<Listener> listeners = matched(event, scope);
  EmitResult result;
  switch (mode) {
    case EmitMode::Emit:
    case EmitMode::Parallel: {
      const EventBus::NextFn next = invalid_next();
      for (const auto& listener : listeners) {
        auto outcome = invoke_handler(listener.handler, payload, next);
        if (outcome.threw) {
          result.errors.push_back(
              HandlerError{listener.token, std::move(outcome.error)});
        } else if (outcome.value.has_value()) {
          result.results.push_back(std::move(*outcome.value));
        }
      }
      return result;
    }
    case EmitMode::Serial: {
      const EventBus::NextFn next = invalid_next();
      for (const auto& listener : listeners) {
        auto outcome = invoke_handler(listener.handler, payload, next);
        if (outcome.threw) {
          result.errors.push_back(
              HandlerError{listener.token, std::move(outcome.error)});
          break;
        }
        if (is_defined(outcome.value)) {
          result.results.push_back(*outcome.value);
          result.value = std::move(*outcome.value);
          break;
        }
      }
      return result;
    }
    case EmitMode::Bail: {
      const EventBus::NextFn next = invalid_next();
      for (const auto& listener : listeners) {
        auto outcome = invoke_handler(listener.handler, payload, next);
        if (outcome.threw) {
          result.errors.push_back(
              HandlerError{listener.token, std::move(outcome.error)});
          break;
        }
        if (is_defined(outcome.value)) {
          result.value = std::move(*outcome.value);
          result.bailed = true;
          break;
        }
      }
      return result;
    }
    case EmitMode::Waterfall: {
      Value current = payload;
      for (const auto& listener : listeners) {
        bool advanced = false;
        EventBus::NextFn next =
            [&](const Value& next_payload) -> std::optional<Value> {
          if (advanced) {
            throw std::runtime_error(
                "waterfall next() called more than once");
          }
          advanced = true;
          current = next_payload;
          return std::nullopt;
        };
        auto outcome = invoke_handler(listener.handler, current, next);
        if (outcome.threw) {
          result.errors.push_back(
              HandlerError{listener.token, std::move(outcome.error)});
          break;
        }
        // Return values are ignored: only next() advances the chain.
      }
      result.value = std::move(current);
      return result;
    }
  }
  return result;
}

EmitResult EventBus::emit(const std::string& event, const Value& payload,
                          const std::string& scope) {
  return emit_mode(EmitMode::Emit, event, payload, scope);
}

EmitResult EventBus::parallel(const std::string& event, const Value& payload,
                              const std::string& scope) {
  return emit_mode(EmitMode::Parallel, event, payload, scope);
}

EmitResult EventBus::serial(const std::string& event, const Value& payload,
                            const std::string& scope) {
  return emit_mode(EmitMode::Serial, event, payload, scope);
}

EmitResult EventBus::bail(const std::string& event, const Value& payload,
                          const std::string& scope) {
  return emit_mode(EmitMode::Bail, event, payload, scope);
}

EmitResult EventBus::waterfall(const std::string& event, const Value& payload,
                               const std::string& scope) {
  return emit_mode(EmitMode::Waterfall, event, payload, scope);
}

std::size_t EventBus::listener_count(const std::string& event) const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::size_t count = 0;
  for (const auto& listener : listeners_) {
    if (listener.event == event) ++count;
  }
  return count;
}

std::size_t EventBus::total_listeners() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return listeners_.size();
}

}  // namespace zeta::framework
