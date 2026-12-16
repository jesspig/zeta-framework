#include "zeta/framework/context.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <utility>

namespace zeta::framework {
namespace {

std::string unique_id(const std::string& prefix) {
  static std::atomic<std::uint64_t> seed{0};
  return prefix + ":" + std::to_string(++seed);
}

std::vector<runtime::CoeffectKey> native_keys(const std::vector<ContextKey>& keys) {
  std::vector<runtime::CoeffectKey> result;
  for (const auto& key : keys) result.push_back(key.native());
  return result;
}

Value checked(runtime::ReflectResult result) {
  if (result.error_code) throw runtime::ReflectAccessException(*result.error_code);
  return result.value.value();
}

struct Domain {
  std::shared_ptr<runtime::FiberSystem> owned_system;
  std::shared_ptr<EventBus> owned_bus;
  runtime::FiberSystem* system;
  EventBus* bus;
  std::map<std::uint64_t, std::pair<std::string, std::optional<std::string>>> versions;
  std::vector<std::shared_ptr<runtime::Fiber>> fibers;
};

}  // namespace

ContextKey define_key(std::string qualified, KeyOptions options) {
  auto pos = qualified.rfind(':');
  if (pos == std::string::npos || !pos) return define_key(std::move(qualified), "", std::move(options));
  return define_key(qualified.substr(0, pos), qualified.substr(pos + 1), std::move(options));
}

ContextKey define_key(std::string ns, std::string name, KeyOptions options) {
  if (!ns.starts_with('@')) ns.insert(ns.begin(), '@');
  name.erase(0, name.find_first_not_of(':'));
  name.erase(name.find_last_not_of(':') + 1);
  ContextKey key;
  key.key_ = runtime::make_key(name);
  key.key_.name_space = ns;
  key.key_.operations = std::move(options.operations);
  if (options.commutative) key.key_.commutative = true;
  key.description_ = name.empty() ? ns : ns + ":" + name;
  key.display_ = name.empty() ? ns : ns + "/" + name;
  return key;
}

struct Context::State {
  std::shared_ptr<Domain> domain;
  std::shared_ptr<runtime::ReflectNode> node;
  runtime::Realm realm;
  std::shared_ptr<runtime::EffectHost> host;
  std::weak_ptr<runtime::Fiber> owner;
  std::vector<std::shared_ptr<State>> children;
  std::vector<Disposer> resources;
  std::vector<Disposer> listeners;
  std::vector<std::string> accepted;
  bool disposed = false;
  bool owns_realm = true;

  void init(std::string uid, std::optional<runtime::Realm> requested) {
    if (uid.empty()) uid = unique_id("ctx");
    realm = requested.value_or(runtime::make_realm("realm:" + uid));
    host = runtime::create_effect_host(uid, domain->system->observer());
    node = runtime::create_node(uid, nullptr, {});
    runtime::bind_realm(node, realm);
    runtime::bind_resolver(node, [weak = std::weak_ptr(domain)](const auto& key, auto requested_realm) {
      auto shared = weak.lock();
      return shared ? shared->system->committed_for(key, requested_realm) : nullptr;
    });
  }

  std::shared_ptr<State> derive(std::shared_ptr<runtime::ReflectNode> next,
                                runtime::Realm target, bool owns) {
    auto child = std::make_shared<State>();
    child->domain = domain;
    child->realm = target;
    child->node = std::move(next);
    child->accepted = accepted;
    child->owns_realm = owns;
    child->host = runtime::create_effect_host(unique_id(host->uid() + ":ctx"), domain->system->observer());
    children.push_back(child);
    return child;
  }

  void declare(const ContextKey& key) {
    for (auto cur = node; cur; cur = cur->parent) {
      cur->keys[key.identity()] = key.native();
      if (cur->isolate.contains(key.identity())) break;
    }
  }

  bool inactive() const {
    if (disposed) return true;
    if (!node->fiber_owner) return false;
    auto fiber = owner.lock();
    return !fiber || fiber->kind() == runtime::LifecycleState::Kind::Disposed;
  }

  runtime::ReflectResult lookup(const ContextKey& key, bool strict, bool committed) const {
    if (inactive()) return {{}, strict ? std::optional<std::string>(runtime::kInactiveAccess) : std::nullopt};
    if (committed && !runtime::find_key(node, key.identity())) {
      return {{}, strict ? std::optional<std::string>(runtime::kUndeclaredAccess) : std::nullopt};
    }
    return committed ? runtime::get_committed(node, key.native(), strict)
                     : runtime::get(node, key.native(), strict);
  }
};

Context::Context(ContextOptions options) : state_(std::make_shared<State>()), root_(true) {
  auto domain = state_->domain = std::make_shared<Domain>();
  domain->owned_bus = std::make_shared<EventBus>();
  domain->owned_system = std::make_shared<runtime::FiberSystem>(
      runtime::FiberSystemOptions{options.observer, {}});
  domain->system = domain->owned_system.get();
  domain->bus = domain->owned_bus.get();
  state_->init(std::move(options.uid), options.realm);
}

Context::Context(runtime::Runtime& runtime, EventBus& bus, std::string realm)
    : state_(std::make_shared<State>()), root_(true) {
  auto domain = state_->domain = std::make_shared<Domain>();
  domain->system = &runtime;
  domain->bus = &bus;
  state_->init({}, runtime::make_realm(std::move(realm)));
}

Context::~Context() { if (root_) dispose(); }
const std::string& Context::realm() const { return state_->realm.label; }
const std::string& Context::uid() const { return state_->host->uid(); }
runtime::Realm Context::realm_id() const { return state_->realm; }
bool Context::disposed() const { return state_->disposed; }
void Context::assert_active() const {
  if (state_->inactive()) throw std::runtime_error("CONTEXT_DISPOSED");
}

Context::Disposer::Disposer(std::function<void()> fn)
    : fn_(std::move(fn)), done_(std::make_shared<std::atomic<bool>>(false)) {}
void Context::Disposer::dispose() const {
  if (fn_ && !done_->exchange(true)) fn_();
}

runtime::ReflectResult Context::read(const ContextKey& key, bool strict) const {
  return state_->lookup(key, strict, false);
}
Value Context::require(const ContextKey& key) const { return checked(read(key)); }
std::optional<Value> Context::get(const ContextKey& key) const { return read(key, false).value; }

ContextView Context::make_view(bool committed) const {
  assert_active();
  ContextView result;
  result.realm_ = realm();
  if (committed) {
    result.write_ = [state = state_](const ContextKey& key, Value value) {
      if (state->inactive()) throw runtime::ReflectAccessException(runtime::kInactiveAccess);
      return runtime::create_proxy(state->node).set(key.native(), std::move(value));
    };
  }
  result.read_ = [state = state_, committed](const auto& key, bool strict) {
    return state->lookup(key, strict, committed);
  };
  result.accepts_ = [state = state_](auto version) { return Context(state).accepts(version); };
  return result;
}
ContextView Context::view() const { return make_view(false); }
ContextView Context::proxy() const { return make_view(true); }
std::optional<Value> ContextView::get(const ContextKey& key) const {
  return read_ ? read_(key, false).value : std::nullopt;
}
runtime::Disposer ContextView::set(const ContextKey& key, Value value) const {
  if (!write_) throw runtime::ReflectAccessException(runtime::kInactiveAccess);
  return write_(key, std::move(value));
}
Value ContextView::require(const ContextKey& key) const {
  if (!read_) throw runtime::ReflectAccessException(runtime::kInactiveAccess);
  return checked(read_(key, true));
}
bool ContextView::accepts(std::string_view version) const { return accepts_ && accepts_(version); }

std::string Context::coeffect_name(const ContextKey& key) const {
  return "@ctx/" + std::to_string(key.identity()) + "/" + key.name();
}

Context::Disposer Context::set(const ContextKey& key, Value value) {
  assert_active();
  state_->declare(key);
  auto restore = runtime::reflect_set(state_->node, key.native(), std::move(value));
  auto announce = [system = state_->domain->system, key, realm = realm_id()] {
    system->notify(std::vector{key.native()}, realm);
  };
  announce();
  Disposer undo([restore, announce] { restore(); announce(); });
  state_->resources.push_back(undo);
  return undo;
}

std::optional<Value> Context::erase(const ContextKey& key) {
  assert_active();
  auto previous = state_->node->store.extract(key.identity());
  if (previous.empty()) return {};
  state_->domain->system->notify(std::vector{key.native()}, realm_id());
  return previous.mapped();
}

Context::Disposer Context::provide(const ContextKey& key, Value value, runtime::ProvideOptions options) {
  assert_active();
  state_->declare(key);
  auto owner = state_->owner.lock();
  const bool standalone = !owner;
  if (standalone) {
    runtime::FiberSpec spec;
    spec.uid = unique_id("provider") + ":" + key.description();
    spec.realm = realm_id();
    spec.provide = {key.native()};
    spec.auto_provide = false;
    auto created = state_->domain->system->create(std::move(spec));
    if (created.error) throw std::runtime_error(created.error->message);
    owner = created.fiber;
  }
  auto binding = owner->provide(key.native(), std::move(value), std::move(options));
  if (binding.error) {
    if (standalone) owner->remove();
    throw std::runtime_error(binding.error->message);
  }
  if (standalone) {
    if (auto error = owner->refresh()) {
      owner->remove();
      throw std::runtime_error(error->message);
    }
  }
  Disposer undo([owner, release = binding.disposer, standalone] {
    auto error = release();
    if (standalone) {
      auto removed = owner->remove();
      if (!error) error = removed;
    }
    if (error) throw std::runtime_error(error->message);
  });
  if (standalone) state_->resources.push_back(undo);
  return undo;
}

Context Context::fork(std::string realm) const {
  assert_active();
  return Context(state_->derive(state_->node, runtime::make_realm(std::move(realm)), true));
}
Context Context::isolate(const ContextKey& key, std::optional<runtime::Realm> realm) const {
  assert_active();
  auto target = realm.value_or(runtime::make_realm(key.description()));
  return Context(state_->derive(runtime::isolate(state_->node, key.native(), target), target, true));
}
Context Context::intercept(const ContextKey& key, Value metadata) const {
  assert_active();
  return Context(state_->derive(runtime::intercept(state_->node, key.native(), std::move(metadata)),
                                realm_id(), false));
}
Context Context::intercept(const ContextKey& key, std::function<Value(const Value&)> transform) const {
  assert_active();
  return Context(state_->derive(runtime::intercept(state_->node, key.native(), std::move(transform)),
                                realm_id(), false));
}

ContextFiber Context::use(Component component, std::optional<Value> config) {
  assert_active();
  auto domain = state_->domain;
  runtime::FiberSpec spec;
  spec.uid = unique_id("fiber");
  spec.realm = realm_id();
  spec.config = std::move(config);
  spec.inject = native_keys(component.inject);
  spec.provide = native_keys(component.provide);
  spec.auto_provide = false;
  spec.parent = state_->owner.lock().get();
  auto declared = spec.inject;
  declared.insert(declared.end(), spec.provide.begin(), spec.provide.end());
  auto node = runtime::create_node(spec.uid, state_->node, declared);
  runtime::bind_realm(node, realm_id());
  auto local = std::make_shared<State>();
  local->domain = domain;
  local->realm = realm_id();
  local->node = node;
  local->owns_realm = false;
  auto context = std::shared_ptr<Context>(new Context(local));
  for (const auto& key : component.provide) {
    domain->versions[key.identity()] = {spec.uid, component.version};
  }
  ContextFiber handle;
  handle.forget_ = [weak = std::weak_ptr(domain), uid = spec.uid, keys = spec.provide] {
    if (auto shared = weak.lock()) {
      for (const auto& key : keys) {
        auto it = shared->versions.find(key.symbol);
        if (it != shared->versions.end() && it->second.first == uid) shared->versions.erase(it);
      }
    }
  };
  auto check_versions = [context, inject = std::move(component.inject),
                         accepts = std::move(component.accepts), name = std::move(component.name)] {
    const auto& versions = context->state_->domain->versions;
    for (const auto& key : inject) {
      auto expected = accepts.find(key.description());
      if (expected == accepts.end()) expected = accepts.find(key.native().name);
      if (expected == accepts.end()) continue;
      auto provider = versions.find(key.identity());
      if (provider == versions.end() || provider->second.second != expected->second) {
        auto version = provider == versions.end() ? std::nullopt : provider->second.second;
        throw std::runtime_error("VERSION_MISMATCH: " + name + " accepts " +
            key.description() + "@" + expected->second + ", provider=" + version.value_or("<unversioned>"));
      }
    }
  };
  if (component.async_apply) {
    spec.async_apply = [context, check_versions, apply = std::move(component.async_apply)](
                           runtime::FiberContext&, const auto& config) {
      check_versions();
      return apply(*context, config);
    };
  } else {
    spec.apply = [context, check_versions, apply = std::move(component.apply)](
                     runtime::FiberContext&, const auto& config) {
      check_versions();
      return apply(*context, config);
    };
  }
  auto created = domain->system->create(std::move(spec));
  if (created.error) {
    handle.forget_();
    throw std::runtime_error(created.error->message);
  }
  handle.fiber_ = created.fiber;
  local->owner = created.fiber;
  local->host = std::shared_ptr<runtime::EffectHost>(&created.fiber->host(), [](auto*) {});
  runtime::bind_fiber(node, created.fiber.get());
  domain->fibers.push_back(created.fiber);
  handle.ready = created.fiber->refresh();
  return handle;
}

std::optional<runtime::EffectError> ContextFiber::remove() {
  forget_();
  return fiber_->remove();
}

runtime::Disposer Context::effect(std::function<runtime::Effect(Context&)> callback,
                                  std::optional<std::string> label) {
  assert_active();
  return state_->host->effect([&](auto&) { return callback(*this); }, std::move(label));
}

runtime::DrainResult Context::notify(std::optional<std::vector<ContextKey>> keys) {
  assert_active();
  auto system = state_->domain->system;
  std::optional<runtime::Realm> target;
  if (keys && state_->node->parent) target = realm_id();
  system->notify(keys ? std::optional(native_keys(*keys)) : std::nullopt, target);
  return system->drain();
}

std::optional<runtime::EffectError> Context::dispose() {
  if (disposed()) return {};
  state_->disposed = true;
  std::vector<runtime::EffectError> errors;
  auto settle = [&](auto run) {
    try {
      if (auto error = run()) {
        for (const auto& message : runtime::flatten_effect_errors(*error)) {
          errors.push_back(runtime::make_effect_error(message));
        }
      }
    } catch (const std::exception& error) {
      errors.push_back(runtime::make_effect_error(error.what()));
    } catch (...) {
      errors.push_back(runtime::make_effect_error("unknown teardown error"));
    }
  };
  auto children = std::move(state_->children);
  for (auto it = children.rbegin(); it != children.rend(); ++it) {
    settle([&] { return Context(*it).dispose(); });
  }
  auto resources = std::move(state_->resources);
  for (auto it = resources.rbegin(); it != resources.rend(); ++it) {
    settle([&]() -> std::optional<runtime::EffectError> { it->dispose(); return {}; });
  }
  auto domain = state_->domain;
  if (state_->owns_realm) {
    const auto fibers = domain->fibers;
    for (auto& fiber : fibers) {
      if ((root_ || fiber->realm() == realm_id()) && fiber->kind() != runtime::LifecycleState::Kind::Disposed) {
        settle([&] { return fiber->remove(); });
      }
    }
    if (root_) domain->fibers.clear();
  }
  settle([&] { return runtime::unload_host(*state_->host); });
  for (auto& off : state_->listeners) off.dispose();
  state_->listeners.clear();
  if (state_->owns_realm) domain->system->dispose_realm(realm_id());
  if (root_) settle([&] { return domain->system->drain().error; });
  if (errors.empty()) return {};
  return runtime::aggregate_effect_error(std::move(errors), "context dispose teardown failed");
}

void Context::set_accepted_versions(std::vector<std::string> versions) {
  state_->accepted = std::move(versions);
}
const std::vector<std::string>& Context::accepted_versions() const { return state_->accepted; }
bool Context::accepts(std::string_view version) const {
  const auto& accepted = state_->accepted;
  return accepted.empty() || std::find(accepted.begin(), accepted.end(), version) != accepted.end();
}

std::uint64_t Context::on(std::string event, EventBus::Handler handler) {
  assert_active();
  auto bus = state_->domain->bus;
  auto token = bus->on(std::move(event), std::move(handler), std::to_string(realm_id().id));
  Disposer off([bus, token] { bus->off(token); });
  if (auto owner = state_->owner.lock()) {
    owner->host().add_raw_disposer([off] { off.dispose(); return std::nullopt; });
  } else {
    state_->listeners.push_back(off);
  }
  return token;
}

Context::Disposer Context::on(std::string event, std::function<void(const Value&)> listener) {
  auto token = on(std::move(event), [listener = std::move(listener)](const Value& payload, const auto&) {
    listener(payload);
    return std::nullopt;
  });
  return Disposer([weak = std::weak_ptr(state_), token] {
    if (auto state = weak.lock(); state && !state->inactive()) state->domain->bus->off(token);
  });
}

EmitResult Context::emit(const std::string& event, const Value& payload) const {
  return emit_mode(EmitMode::Emit, event, payload);
}

EmitResult Context::emit_mode(EmitMode mode, const std::string& event, const Value& payload) const {
  if (disposed()) return {};
  return state_->domain->bus->emit_mode(mode, event, payload, std::to_string(realm_id().id));
}

Registry define_registry(std::string name, Registry::Options options) {
  Registry registry;
  registry.name_ = std::move(name);
  registry.version_ = options.version;
  registry.realm_symbol_ = std::move(options.realm_symbol);
  registry.realm_ = registry.realm_symbol_ ? registry.realm_symbol_->label : std::move(options.realm);
  registry.compose_ = std::move(options.compose);
  registry.fallback_ = std::move(options.fallback);
  registry.state_->compare = std::move(options.compare);
  return registry;
}

std::vector<Value> Registry::contributions() const {
  const std::lock_guard<std::mutex> lock(state_->mu);
  return state_->contributions;
}

Value Registry::compose(const std::vector<Value>& items) const {
  return compose_ ? compose_(items) : Value::null();
}

std::vector<std::string> Registry::errors() const {
  const std::lock_guard<std::mutex> lock(state_->mu);
  return state_->errors;
}

std::size_t Registry::error_count() const {
  const std::lock_guard<std::mutex> lock(state_->mu);
  return state_->errors.size();
}

Context::Disposer Registry::watch(WatchFn listener) {
  auto state = state_;
  std::uint64_t id = 0;
  {
    const std::lock_guard<std::mutex> lock(state->mu);
    id = state->next_watcher++;
    state->watchers.emplace_back(id, std::move(listener));
  }
  return Context::Disposer([state, id] {
    const std::lock_guard<std::mutex> lock(state->mu);
    auto& watchers = state->watchers;
    for (auto it = watchers.begin(); it != watchers.end(); ++it) {
      if (it->first == id) {
        watchers.erase(it);
        return;
      }
    }
  });
}

void Registry::notify_watchers() {
  std::vector<WatchFn> watchers;
  {
    const std::lock_guard<std::mutex> lock(state_->mu);
    for (const auto& entry : state_->watchers) watchers.push_back(entry.second);
  }
  for (auto& watcher : watchers) {
    try {
      watcher(*this);
    } catch (const std::exception& error) {
      const std::lock_guard<std::mutex> lock(state_->mu);
      state_->errors.push_back(error.what());
    } catch (...) {
      const std::lock_guard<std::mutex> lock(state_->mu);
      state_->errors.push_back("unknown watcher exception");
    }
  }
}

Context::Disposer contribute(Registry& registry, Value value) {
  auto state = registry.state_;
  {
    const std::lock_guard<std::mutex> lock(state->mu);
    if (state->compare) {
      auto& items = state->contributions;
      auto it = items.begin();
      for (; it != items.end(); ++it) {
        if (state->compare(*it, value) > 0) break;
      }
      items.insert(it, value);
    } else {
      state->contributions.push_back(value);
    }
  }
  registry.notify_watchers();
  bool armed = true;
  return Context::Disposer([state, value, registry, armed]() mutable {
    if (!armed) return;
    armed = false;
    {
      const std::lock_guard<std::mutex> lock(state->mu);
      auto& items = state->contributions;
      auto it = std::find(items.begin(), items.end(), value);
      if (it != items.end()) items.erase(it);
    }
    registry.notify_watchers();
  });
}

Value resolve_registry(Registry& registry) {
  try {
    return registry.compose(registry.contributions());
  } catch (const std::exception& error) {
    const std::lock_guard<std::mutex> lock(registry.state_->mu);
    registry.state_->errors.push_back(error.what());
    return registry.fallback();
  } catch (...) {
    const std::lock_guard<std::mutex> lock(registry.state_->mu);
    registry.state_->errors.push_back("unknown compose exception");
    return registry.fallback();
  }
}

}  // namespace zeta::framework
