#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/framework/events.hpp"
#include "zeta/framework/objects.hpp"
#include "zeta/runtime/reflect.hpp"

namespace zeta::framework {

struct KeyOptions {
  std::optional<std::map<std::string, std::function<Value(const Value&)>>> operations;
  bool commutative = false;
};

class ContextKey {
 public:
  ContextKey() = default;
  const std::string& description() const { return description_; }
  const std::string& name() const { return display_; }
  const runtime::CoeffectKey& native() const { return key_; }
  std::uint64_t identity() const { return key_.symbol; }
  bool valid() const { return identity() != 0; }
  bool operator==(const ContextKey& other) const { return key_ == other.key_; }

 private:
  friend ContextKey define_key(std::string, std::string, KeyOptions);
  runtime::CoeffectKey key_;
  std::string description_;
  std::string display_;
};

ContextKey define_key(std::string qualified, KeyOptions options = {});
ContextKey define_key(std::string ns, std::string name, KeyOptions options = {});

class Context;
struct Component {
  std::string name;
  std::optional<std::string> version;
  std::vector<ContextKey> inject;
  std::vector<ContextKey> provide;
  std::map<std::string, std::string> accepts;
  std::function<runtime::Effect(Context&, const std::optional<Value>&)> apply;
  std::function<std::future<runtime::Effect>(Context&, const std::optional<Value>&)> async_apply;
};

inline Component define_component(Component spec) { return spec; }

class ContextFiber {
 public:
  const std::string& uid() const { return fiber_->uid(); }
  runtime::LifecycleState state() const { return fiber_->state(); }
  std::uint64_t revision() const { return fiber_->revision(); }
  std::optional<runtime::EffectError> update(std::optional<Value> config = {}) {
    return fiber_->update(std::move(config));
  }
  std::optional<runtime::EffectError> remove();
  std::optional<runtime::EffectError> ready;

 private:
  friend class Context;
  std::shared_ptr<runtime::Fiber> fiber_;
  std::function<void()> forget_;
};

class ContextView {
 public:
  ContextView() = default;
  std::optional<Value> get(const ContextKey& key) const;
  Value require(const ContextKey& key) const;
  Value registry_get(const ContextKey& key) const { return require(key); }
  Value operator[](const ContextKey& key) const { return require(key); }
  runtime::Disposer set(const ContextKey& key, Value value) const;
  bool has(const ContextKey& key) const { return get(key).has_value(); }
  const std::string& realm() const { return realm_; }
  bool accepts(std::string_view version) const;
  bool valid() const { return static_cast<bool>(read_); }

 private:
  friend class Context;
  std::function<runtime::ReflectResult(const ContextKey&, bool)> read_;
  std::function<runtime::Disposer(const ContextKey&, Value)> write_;
  std::function<bool(std::string_view)> accepts_;
  std::string realm_;
};

struct ContextOptions {
  std::string uid;
  runtime::EffectObserver* observer = nullptr;
  std::optional<runtime::Realm> realm;
};

class Context {
 public:
  class Disposer {
   public:
    Disposer() = default;
    explicit Disposer(std::function<void()> fn);
    void dispose() const;
    bool disposed() const { return done_ && done_->load(); }
    explicit operator bool() const { return fn_ != nullptr; }

   private:
    std::function<void()> fn_;
    std::shared_ptr<std::atomic<bool>> done_;
  };

  explicit Context(ContextOptions options = {});
  Context(runtime::Runtime& runtime, EventBus& bus, std::string realm = "");
  ~Context();
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;
  const std::string& realm() const;
  const std::string& uid() const;
  runtime::Realm realm_id() const;
  bool disposed() const;
  ContextKey define_key(std::string qualified) const {
    return framework::define_key(std::move(qualified));
  }
  ContextKey define_key(std::string ns, std::string name) const {
    return framework::define_key(std::move(ns), std::move(name));
  }
  runtime::ReflectResult read(const ContextKey& key, bool strict = true) const;
  Value require(const ContextKey& key) const;
  std::optional<Value> get(const ContextKey& key) const;
  bool has(const ContextKey& key) const { return get(key).has_value(); }
  Disposer set(const ContextKey& key, Value value);
  std::optional<Value> erase(const ContextKey& key);
  Disposer provide(const ContextKey& key, Value value, runtime::ProvideOptions options = {});
  Context fork(std::string realm) const;
  Context isolate(const ContextKey& key, std::optional<runtime::Realm> realm = {}) const;
  Context intercept(const ContextKey& key, Value metadata) const;
  Context intercept(const ContextKey& key, std::function<Value(const Value&)> transform) const;
  ContextView view() const;
  ContextView proxy() const;
  ContextFiber use(Component component, std::optional<Value> config = {});
  runtime::Disposer effect(std::function<runtime::Effect(Context&)> callback,
                           std::optional<std::string> label = {});
  runtime::DrainResult notify(std::optional<std::vector<ContextKey>> keys = {});
  std::optional<runtime::EffectError> dispose();
  void set_accepted_versions(std::vector<std::string> versions);
  const std::vector<std::string>& accepted_versions() const;
  bool accepts(std::string_view version) const;
  std::string coeffect_name(const ContextKey& key) const;
  std::uint64_t on(std::string event, EventBus::Handler handler);
  Disposer on(std::string event, std::function<void(const Value&)> listener);
  EmitResult emit(const std::string& event, const Value& payload = Value::null()) const;
  EmitResult emit_mode(EmitMode mode, const std::string& event, const Value& payload) const;

 private:
  struct State;
  explicit Context(std::shared_ptr<State> state) : state_(std::move(state)) {}
  void assert_active() const;
  ContextView make_view(bool committed) const;
  std::shared_ptr<State> state_;
  bool root_ = false;
};

inline Context create_context(ContextOptions options = {}) { return Context(std::move(options)); }
inline ContextView create_view(const Context& ctx) { return ctx.proxy(); }
inline ContextView create_compat_accessor(const Context& ctx) { return ctx.proxy(); }
inline ContextFiber use(Context& ctx, Component component, std::optional<Value> config = {}) {
  return ctx.use(std::move(component), std::move(config));
}
inline runtime::DrainResult notify(Context& ctx, std::optional<std::vector<ContextKey>> keys = {}) {
  return ctx.notify(std::move(keys));
}
inline Context::Disposer on(Context& ctx, std::string event, std::function<void(const Value&)> handler) {
  return ctx.on(std::move(event), std::move(handler));
}

// Ordered contribution registry (context-registry in the TS module).
class Registry {
 public:
  using ComposeFn = std::function<Value(const std::vector<Value>&)>;
  using WatchFn = std::function<void(Registry&)>;
  using CompareFn = std::function<int(const Value&, const Value&)>;

  struct Options {
    std::uint64_t version = 0;
    std::string realm;
    ComposeFn compose;
    Value fallback = Value::null();
    CompareFn compare;
    std::optional<runtime::Realm> realm_symbol;
  };

  Registry() = default;
  const std::string& name() const { return name_; }
  std::uint64_t version() const { return version_; }
  const std::optional<runtime::Realm>& realm_symbol() const { return realm_symbol_; }
  const std::string& realm() const { return realm_; }
  std::vector<Value> contributions() const;
  Value compose(const std::vector<Value>& items) const;
  Value fallback() const { return fallback_; }
  std::vector<std::string> errors() const;
  std::size_t error_count() const;

  // Registers a watcher; the returned Disposer removes it once.
  Context::Disposer watch(WatchFn listener);

 private:
  friend Registry define_registry(std::string name, Registry::Options options);
  friend Context::Disposer contribute(Registry& registry, Value value);
  friend Value resolve_registry(Registry& registry);
  void notify_watchers();
  struct State {
    mutable std::mutex mu;
    std::vector<Value> contributions;
    std::vector<std::pair<std::uint64_t, WatchFn>> watchers;
    std::uint64_t next_watcher = 1;
    std::vector<std::string> errors;
    CompareFn compare;
  };
  std::shared_ptr<State> state_ = std::make_shared<State>();
  std::string name_;
  std::uint64_t version_ = 0;
  std::optional<runtime::Realm> realm_symbol_;
  std::string realm_;
  ComposeFn compose_;
  Value fallback_ = Value::null();
};

Registry define_registry(std::string name, Registry::Options options);

// Registers one contribution; the disposer removes the same entry.
Context::Disposer contribute(Registry& registry, Value value);

// Composes a snapshot; a throwing compose is recorded in errors() and
// the fallback is returned instead.
Value resolve_registry(Registry& registry);

}  // namespace zeta::framework
