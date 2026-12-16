#include "zeta/framework/context.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <utility>

namespace zeta::framework {
namespace {

std::uint64_t next_key_identity() {
  static std::atomic<std::uint64_t> counter{1};
  return counter.fetch_add(1);
}

std::string strip_at(std::string text) {
  if (!text.empty() && text.front() == '@') text.erase(text.begin());
  return text;
}

}  // namespace

ContextKey define_key(std::string description) {
  ContextKey key;
  key.description_ = description;
  key.name_ = (!description.empty() && description.front() == '@')
                  ? description
                  : "@" + description;
  key.identity_ = next_key_identity();
  return key;
}

ContextKey define_key(std::string description, std::string ns) {
  ContextKey key;
  key.description_ = description;
  key.name_ = "@" + ns + "/" + strip_at(description);
  key.identity_ = next_key_identity();
  return key;
}

std::optional<Value> ContextView::get(const ContextKey& key) const {
  return context_ != nullptr ? context_->get(key) : std::nullopt;
}

bool ContextView::has(const ContextKey& key) const {
  return context_ != nullptr && context_->has(key);
}

const std::string& ContextView::realm() const {
  static const std::string empty;
  return context_ != nullptr ? context_->realm() : empty;
}

bool ContextView::accepts(std::string_view version) const {
  return context_ != nullptr && context_->accepts(version);
}

Context::Context(runtime::Runtime& runtime, EventBus& bus, std::string realm)
    : runtime_(runtime),
      bus_(bus),
      realm_(std::move(realm)),
      state_(std::make_shared<State>()) {}

Context::Context(runtime::Runtime& runtime, EventBus& bus, std::string realm,
                 std::shared_ptr<State> state,
                 std::vector<std::string> accepted_versions)
    : runtime_(runtime),
      bus_(bus),
      realm_(std::move(realm)),
      state_(std::move(state)),
      accepted_versions_(std::move(accepted_versions)) {}

std::string Context::coeffect_name(const ContextKey& key) const {
  return "@ctx/" + std::to_string(key.identity()) + "/" + key.name();
}

std::optional<Value> Context::get(const ContextKey& key) const {
  const std::lock_guard<std::recursive_mutex> lock(state_->mu);
  auto it = state_->entries.find(key.identity());
  if (it == state_->entries.end()) return std::nullopt;
  return it->second.value;
}

bool Context::has(const ContextKey& key) const {
  const std::lock_guard<std::recursive_mutex> lock(state_->mu);
  return state_->entries.contains(key.identity());
}

Context::Disposer Context::set(const ContextKey& key, Value value) {
  std::optional<Value> previous;
  {
    const std::lock_guard<std::recursive_mutex> lock(state_->mu);
    auto it = state_->entries.find(key.identity());
    if (it != state_->entries.end()) previous = it->second.value;
    State::Entry entry;
    entry.value = value;
    entry.generation = state_->next_generation++;
    state_->entries[key.identity()] = std::move(entry);
  }
  runtime_.set_coeffect(coeffect_name(key), value);
  auto state = state_;
  auto& runtime = runtime_;
  const std::string mirror = coeffect_name(key);
  const std::uint64_t identity = key.identity();
  // The TS set() inverse restores the captured binding unconditionally.
  return Disposer([state, &runtime, mirror, identity, previous] {
    const std::lock_guard<std::recursive_mutex> lock(state->mu);
    if (previous.has_value()) {
      State::Entry restored;
      restored.value = *previous;
      restored.generation = state->next_generation++;
      state->entries[identity] = std::move(restored);
      runtime.set_coeffect(mirror, *previous);
    } else {
      state->entries.erase(identity);
      runtime.erase_coeffect(mirror);
    }
  });
}

std::optional<Value> Context::erase(const ContextKey& key) {
  std::optional<Value> previous;
  {
    const std::lock_guard<std::recursive_mutex> lock(state_->mu);
    auto it = state_->entries.find(key.identity());
    if (it == state_->entries.end()) return std::nullopt;
    previous = it->second.value;
    state_->entries.erase(it);
  }
  runtime_.erase_coeffect(coeffect_name(key));
  return previous;
}

Context::Disposer Context::provide(const ContextKey& key, Value value) {
  struct Snapshot {
    bool existed = false;
    Value value;
  };
  Snapshot previous;
  std::uint64_t my_generation = 0;
  {
    const std::lock_guard<std::recursive_mutex> lock(state_->mu);
    auto it = state_->entries.find(key.identity());
    if (it != state_->entries.end()) {
      previous.existed = true;
      previous.value = it->second.value;
    }
    State::Entry entry;
    entry.value = value;
    entry.generation = state_->next_generation++;
    my_generation = entry.generation;
    state_->entries[key.identity()] = std::move(entry);
  }
  runtime_.set_coeffect(coeffect_name(key), value);
  auto state = state_;
  auto& runtime = runtime_;
  const std::string mirror = coeffect_name(key);
  const std::uint64_t identity = key.identity();
  return Disposer([state, &runtime, mirror, identity, my_generation,
                   previous] {
    const std::lock_guard<std::recursive_mutex> lock(state->mu);
    auto it = state->entries.find(identity);
    if (it == state->entries.end() || it->second.generation != my_generation) {
      return;
    }
    if (previous.existed) {
      State::Entry restored;
      restored.value = previous.value;
      restored.generation = state->next_generation++;
      it->second = std::move(restored);
      runtime.set_coeffect(mirror, previous.value);
    } else {
      state->entries.erase(it);
      runtime.erase_coeffect(mirror);
    }
  });
}

Context Context::fork(std::string realm) const {
  return Context(runtime_, bus_, std::move(realm), state_, accepted_versions_);
}

void Context::set_accepted_versions(std::vector<std::string> versions) {
  accepted_versions_ = std::move(versions);
}

bool Context::accepts(std::string_view version) const {
  if (accepted_versions_.empty()) return true;
  for (const auto& accepted : accepted_versions_) {
    if (accepted == version) return true;
  }
  return false;
}

std::uint64_t Context::on(std::string event, EventBus::Handler handler) {
  return bus_.on(std::move(event), std::move(handler), realm_);
}

EmitResult Context::emit(const std::string& event, const Value& payload) const {
  return bus_.emit(event, payload, realm_);
}

EmitResult Context::emit_mode(EmitMode mode, const std::string& event,
                              const Value& payload) const {
  return bus_.emit_mode(mode, event, payload, realm_);
}

Registry define_registry(std::string name, Registry::Options options) {
  Registry registry;
  registry.name_ = std::move(name);
  registry.version_ = options.version;
  registry.realm_ = std::move(options.realm);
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
