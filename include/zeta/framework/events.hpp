#pragma once

#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/framework/objects.hpp"
#include "zeta/runtime/events.hpp"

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

struct EventBusOptions {
  std::function<void(const runtime::EffectError&)> on_error;
  std::function<runtime::Disposer(runtime::Disposer)> ctx_effect;
};
using runtime::DispatchOptions;
using runtime::make_event_scope;

class EventBus {
 public:
  using NextFn =
      std::function<std::optional<Value>(const Value& next_payload)>;
  using Handler = std::function<std::optional<Value>(
      const Value& payload, const NextFn& next)>;

  using AsyncHandler = std::function<std::future<std::optional<Value>>(Value, NextFn)>;
  explicit EventBus(EventBusOptions options = {}) : options_(std::move(options)) {}
  ~EventBus();
  void drain();
  std::uint64_t on(std::string event, Handler handler, std::string scope = "");
  std::uint64_t on_async(std::string event, AsyncHandler handler, std::string scope = "");
  runtime::Disposer on(std::string event, runtime::EventListener listener, DispatchOptions options = {});
  EmitResult emit(const std::string& event, const Value& payload, DispatchOptions options);
  EmitResult parallel(const std::string& event, const Value& payload, DispatchOptions options);
  EmitResult serial(const std::string& event, const Value& payload, DispatchOptions options);
  EmitResult bail(const std::string& event, const Value& payload, DispatchOptions options);
  EmitResult waterfall(const std::string& event, const Value& payload, DispatchOptions options);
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
    AsyncHandler async;
  };
  std::vector<Listener> matched(const std::string& event,
                                const std::string& scope) const;

  std::uint64_t attach(Listener listener, runtime::Disposer* disposer = nullptr);
  struct Subscriptions {
    std::mutex mu;
    std::vector<Listener> listeners;
    std::uint64_t next = 1;
  };
  std::shared_ptr<Subscriptions> subscriptions_ = std::make_shared<Subscriptions>();
  EventBusOptions options_;
  std::mutex mu_;
  std::vector<std::future<void>> pending_;
};

inline std::shared_ptr<EventBus> create_event_bus(EventBusOptions options = {}) {
  return std::make_shared<EventBus>(std::move(options));
}

}  // namespace zeta::framework
