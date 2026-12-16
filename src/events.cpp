#include "zeta/framework/events.hpp"

#include <stdexcept>
#include <utility>

namespace zeta::framework {
namespace {

std::string scope_name(DispatchOptions options) {
  return options.scope ? "scope:" + std::to_string(options.scope->id) : "";
}

EventBus::NextFn invalid_next() {
  return [](const Value&) -> std::optional<Value> {
    throw std::runtime_error(
        "next() is only available in waterfall mode");
  };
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

EventBus::~EventBus() { drain(); }

void EventBus::drain() {
  std::vector<std::future<void>> pending;
  {
    std::lock_guard lock(mu_);
    pending.swap(pending_);
  }
  for (auto& task : pending) task.wait();
}

std::uint64_t EventBus::attach(Listener listener, runtime::Disposer* disposer) {
  std::uint64_t token;
  {
    std::lock_guard lock(subscriptions_->mu);
    token = listener.token = subscriptions_->next++;
    subscriptions_->listeners.push_back(std::move(listener));
  }
  runtime::Disposer detach = [weak = std::weak_ptr(subscriptions_), token] {
    if (auto subscriptions = weak.lock()) {
      std::lock_guard lock(subscriptions->mu);
      std::erase_if(subscriptions->listeners, [token](const auto& item) { return item.token == token; });
    }
    return std::nullopt;
  };
  if (options_.ctx_effect) detach = options_.ctx_effect(detach);
  if (disposer) *disposer = std::move(detach);
  return token;
}

std::uint64_t EventBus::on(std::string event, Handler handler, std::string scope) {
  return attach({0, std::move(event), std::move(scope), std::move(handler), {}});
}

std::uint64_t EventBus::on_async(std::string event, AsyncHandler handler, std::string scope) {
  return attach({0, std::move(event), std::move(scope), {}, std::move(handler)});
}

runtime::Disposer EventBus::on(std::string event, runtime::EventListener listener,
                               DispatchOptions options) {
  runtime::Disposer disposer;
  Handler handler = [listener = std::move(listener)](const Value& input, const auto&) {
    return listener(input);
  };
  attach({0, std::move(event), scope_name(options), std::move(handler), {}}, &disposer);
  return disposer;
}

EmitResult EventBus::emit(const std::string& event, const Value& payload, DispatchOptions options) {
  return emit(event, payload, scope_name(options));
}

EmitResult EventBus::parallel(const std::string& event, const Value& payload, DispatchOptions options) {
  return parallel(event, payload, scope_name(options));
}

EmitResult EventBus::serial(const std::string& event, const Value& payload, DispatchOptions options) {
  return serial(event, payload, scope_name(options));
}

EmitResult EventBus::bail(const std::string& event, const Value& payload, DispatchOptions options) {
  return bail(event, payload, scope_name(options));
}

EmitResult EventBus::waterfall(const std::string& event, const Value& payload, DispatchOptions options) {
  return waterfall(event, payload, scope_name(options));
}

bool EventBus::off(std::uint64_t token) {
  std::lock_guard lock(subscriptions_->mu);
  return std::erase_if(subscriptions_->listeners, [token](const auto& item) {
    return item.token == token;
  }) != 0;
}

std::vector<EventBus::Listener> EventBus::matched(
    const std::string& event, const std::string& scope) const {
  std::lock_guard lock(subscriptions_->mu);
  std::vector<Listener> out;
  for (const auto& item : subscriptions_->listeners) {
    if (item.event == event && (scope.empty() || item.scope == scope)) out.push_back(item);
  }
  return out;
}

EmitResult EventBus::emit_mode(EmitMode mode, const std::string& event,
                               const Value& payload, const std::string& scope) {
  const auto listeners = matched(event, scope);
  EmitResult result;
  auto dispatch = runtime::create_event_bus();
  bool stopped = false;
  struct Outcome {
    std::optional<Value> value;
    std::future<std::optional<Value>> pending;
    std::optional<HandlerError> error;
  };
  std::vector<Outcome> outcomes(listeners.size());
  for (std::size_t i = 0; i < listeners.size(); ++i) {
    auto invoke = [&, i](const Value& input, NextFn next) -> std::optional<Value> {
      if (stopped) return {};
      const auto& listener = listeners[i];
      auto& out = outcomes[i];
      auto fail = [&](std::string message) {
        out.error = HandlerError{listener.token, std::move(message)};
        stopped = mode != EmitMode::Emit && mode != EmitMode::Parallel;
        if (mode == EmitMode::Emit && options_.on_error) {
          options_.on_error(runtime::make_effect_error(out.error->message));
        }
      };
      try {
        if (listener.async) {
          auto pending = listener.async(input, std::move(next));
          if (mode == EmitMode::Emit) {
            auto task = std::async(std::launch::async, [future = std::move(pending),
                                                        report = options_.on_error]() mutable {
              try { future.get(); }
              catch (const std::exception& e) { if (report) report(runtime::make_effect_error(e.what())); }
              catch (...) { if (report) report(runtime::make_effect_error("unknown error")); }
            });
            std::lock_guard lock(mu_);
            std::erase_if(pending_, [](auto& work) {
              return work.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
            });
            pending_.push_back(std::move(task));
          } else if (mode == EmitMode::Parallel) {
            out.pending = std::move(pending);
          } else {
            out.value = pending.get();
          }
        } else {
          out.value = listener.handler(input, next);
        }
        return out.value;
      } catch (const std::exception& error) {
        fail(error.what());
      } catch (...) {
        fail("unknown error");
      }
      return {};
    };
    if (mode == EmitMode::Waterfall) {
      dispatch->on_waterfall(event, [invoke](const Value& input, const auto& next) {
        invoke(input, [next, advanced = false](const Value& value) mutable {
          if (advanced) throw std::runtime_error("waterfall next() called more than once");
          advanced = true;
          next(value);
          return std::nullopt;
        });
      });
    } else {
      dispatch->on(event, [invoke](const auto& input) { return invoke(input, invalid_next()); });
    }
  }
  switch (mode) {
    case EmitMode::Emit: dispatch->emit(event, payload); break;
    case EmitMode::Parallel: dispatch->parallel(event, payload); break;
    case EmitMode::Serial: result.value = dispatch->serial(event, payload).value; break;
    case EmitMode::Bail: result.bailed = dispatch->bail(event, payload).bailed; break;
    case EmitMode::Waterfall: result.value = dispatch->waterfall(event, payload).value; break;
  }
  for (std::size_t i = 0; i < outcomes.size(); ++i) {
    auto& out = outcomes[i];
    if (out.pending.valid()) {
      try { out.value = out.pending.get(); }
      catch (const std::exception& e) { out.error = HandlerError{listeners[i].token, e.what()}; }
      catch (...) { out.error = HandlerError{listeners[i].token, "unknown error"}; }
    }
    if (out.error) result.errors.push_back(*out.error);
    if (!out.value) continue;
    if (mode == EmitMode::Emit || mode == EmitMode::Parallel) result.results.push_back(*out.value);
    if (mode == EmitMode::Bail && result.bailed) result.value = *out.value;
  }
  if (mode == EmitMode::Serial && result.value) result.results.push_back(*result.value);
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
  std::lock_guard lock(subscriptions_->mu);
  std::size_t count = 0;
  for (const auto& listener : subscriptions_->listeners) {
    if (listener.event == event) ++count;
  }
  return count;
}

std::size_t EventBus::total_listeners() const {
  std::lock_guard lock(subscriptions_->mu);
  return subscriptions_->listeners.size();
}

}  // namespace zeta::framework
