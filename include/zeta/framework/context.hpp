#pragma once

// Context facade (IF-05 companion): symbol-identity keys, realms,
// binding get/set/provide semantics, read views, and the accepts
// version gate.
//
// define_key mints a fresh identity on every call: two keys with the
// same description are different keys (symbol identity). The display
// name carries an "@" prefix (optionally "@namespace/name").
//
// A Context owns (or shares, when forked) a binding store. set()
// installs a value and returns a Disposer that restores the captured
// previous binding unconditionally (the TS set() inverse). provide()
// installs a value and returns a Disposer that restores the previous
// binding -- but only when the current binding is still the one
// provide installed (identity-checked disposal, mirroring slot
// identity: a later overwrite is not undone).
// Every write also mirrors into the runtime coeffect store under a
// deterministic per-key name (see coeffect_name), so runtime fibers
// whose requirements name that coeffect activate and deactivate with
// context writes. The mirror is the single adapter point if the
// runtime coeffect key type changes.
//
// Events registered through a context are bucketed by its realm.
//
// A Registry is the contribution fan-in companion: values are kept in
// comparator order (or insertion order without one), compose derives a
// single value, and compose/ watcher exceptions are collected in
// errors() instead of escaping. resolve() returns the fallback when
// compose throws.

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/framework/events.hpp"
#include "zeta/framework/objects.hpp"
#include "zeta/runtime/fiber.hpp"

namespace zeta::framework {

class ContextKey {
 public:
  ContextKey() = default;
  const std::string& description() const { return description_; }
  const std::string& name() const { return name_; }
  std::uint64_t identity() const { return identity_; }
  bool valid() const { return identity_ != 0; }
  bool operator==(const ContextKey& other) const {
    return identity_ == other.identity_;
  }
  bool operator!=(const ContextKey& other) const { return !(*this == other); }

 private:
  friend ContextKey define_key(std::string description);
  friend ContextKey define_key(std::string description, std::string ns);
  std::string description_;
  std::string name_;
  std::uint64_t identity_ = 0;
};

// Mints a new unique key identity per call. name() is "@"+description
// unless the description already starts with "@".
ContextKey define_key(std::string description);
// name() is "@"+ns+"/"+description (leading "@" stripped first).
ContextKey define_key(std::string description, std::string ns);

class Context;

class ContextView {
 public:
  ContextView() = default;
  explicit ContextView(const Context* context) : context_(context) {}
  std::optional<Value> get(const ContextKey& key) const;
  bool has(const ContextKey& key) const;
  const std::string& realm() const;
  bool accepts(std::string_view version) const;
  bool valid() const { return context_ != nullptr; }

 private:
  const Context* context_ = nullptr;
};

class Context {
 public:
  class Disposer {
   public:
    Disposer() = default;
    explicit Disposer(std::function<void()> fn) : fn_(std::move(fn)) {}
    void dispose() {
      if (!disposed_ && fn_) {
        disposed_ = true;
        fn_();
      }
    }
    bool disposed() const { return disposed_; }
    explicit operator bool() const { return fn_ != nullptr; }

   private:
    std::function<void()> fn_;
    bool disposed_ = false;
  };

  Context(runtime::Runtime& runtime, EventBus& bus, std::string realm = "");
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;

  const std::string& realm() const { return realm_; }

  ContextKey define_key(std::string description) const {
    return zeta::framework::define_key(std::move(description));
  }
  ContextKey define_key(std::string description, std::string ns) const {
    return zeta::framework::define_key(std::move(description), std::move(ns));
  }

  std::optional<Value> get(const ContextKey& key) const;
  bool has(const ContextKey& key) const;
  // Installs a binding and returns a Disposer that restores the
  // previous binding (or erases it when none existed).
  Disposer set(const ContextKey& key, Value value);
  std::optional<Value> erase(const ContextKey& key);
  // Installs a binding whose Disposer only restores it while this
  // binding is still current (identity-checked inverse).
  Disposer provide(const ContextKey& key, Value value);

  // Shares the binding store (and runtime mirror) under a new realm.
  Context fork(std::string realm) const;
  ContextView view() const { return ContextView(this); }
  // Read-through alias of view(): C++ has no proxy traps, so proxy()
  // exposes the same live read view.
  ContextView proxy() const { return ContextView(this); }

  void set_accepted_versions(std::vector<std::string> versions);
  const std::vector<std::string>& accepted_versions() const {
    return accepted_versions_;
  }
  // Exact-match version gate. An empty accepted list means no gate.
  bool accepts(std::string_view version) const;

  std::string coeffect_name(const ContextKey& key) const;

  std::uint64_t on(std::string event, EventBus::Handler handler);
  EmitResult emit(const std::string& event, const Value& payload) const;
  EmitResult emit_mode(EmitMode mode, const std::string& event,
                       const Value& payload) const;

 private:
  struct State {
    struct Entry {
      Value value;
      std::uint64_t generation = 0;
    };
    mutable std::recursive_mutex mu;
    std::map<std::uint64_t, Entry> entries;
    std::uint64_t next_generation = 1;
  };
  Context(runtime::Runtime& runtime, EventBus& bus, std::string realm,
          std::shared_ptr<State> state,
          std::vector<std::string> accepted_versions);

  runtime::Runtime& runtime_;
  EventBus& bus_;
  std::string realm_;
  std::shared_ptr<State> state_;
  std::vector<std::string> accepted_versions_;
};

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
  };

  Registry() = default;
  const std::string& name() const { return name_; }
  std::uint64_t version() const { return version_; }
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
