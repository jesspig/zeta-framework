#include "test_framework.hpp"

#include <stdexcept>

#include "zeta/framework/context.hpp"

using namespace zeta::framework;

namespace {

Value num(std::int64_t n) { return Value::i64(n); }

}  // namespace

int main() {
  // Symbol identity: every define_key call is a distinct key.
  {
    auto first = define_key("feature.flag");
    auto second = define_key("feature.flag");
    CHECK(first.valid());
    CHECK(first != second);
    CHECK_EQ(first.description(), std::string("@feature.flag"));
    CHECK_EQ(first.name(), std::string("@feature.flag"));
    auto namespaced = define_key("zeta", "flag");
    CHECK_EQ(namespaced.name(), std::string("@zeta/flag"));
    auto already = define_key("@already");
    CHECK_EQ(already.name(), std::string("@already"));
  }

  zeta::runtime::Runtime runtime;
  EventBus bus;
  Context ctx(runtime, bus, "realm-main");
  CHECK_EQ(ctx.realm(), std::string("realm-main"));

  // get/set binding; set's Disposer restores the captured binding.
  {
    auto key_a = define_key("shared.name");
    auto key_b = define_key("shared.name");
    CHECK(!ctx.has(key_a));
    CHECK(!ctx.get(key_a).has_value());
    auto first = ctx.set(key_a, num(1));
    CHECK(!first.disposed());
    CHECK_EQ(ctx.get(key_a)->as_i64(), std::optional<std::int64_t>(1));
    // Same description, different identity: fully isolated.
    CHECK(!ctx.has(key_b));
    auto second = ctx.set(key_a, num(2));
    CHECK_EQ(ctx.get(key_a)->as_i64(), std::optional<std::int64_t>(2));
    second.dispose();
    CHECK_EQ(ctx.get(key_a)->as_i64(), std::optional<std::int64_t>(1));
    first.dispose();
    CHECK(!ctx.has(key_a));
    CHECK(!ctx.erase(key_a).has_value());
  }

  // Revocation expires the capability even when a local value exists.
  {
    auto key = define_key("provided.value");
    ctx.set(key, num(10));
    auto disposer = ctx.provide(key, num(20));
    CHECK_EQ(ctx.get(key)->as_i64(), std::optional<std::int64_t>(20));
    disposer.dispose();
    CHECK(disposer.disposed());
    CHECK_EQ(ctx.read(key).error_code.value_or(""), "CAPABILITY_EXPIRED");
    disposer.dispose();
    CHECK_EQ(ctx.read(key).error_code.value_or(""), "CAPABILITY_EXPIRED");

    // A later overwrite is not undone by the stale disposer.
    auto stale = ctx.provide(key, num(30));
    ctx.set(key, num(40));
    stale.dispose();
    CHECK(!ctx.has(key));
    CHECK_EQ(ctx.erase(key), num(40));
  }
  {
    // provide on an absent key erases on dispose.
    auto key = define_key("provided.absent");
    auto disposer = ctx.provide(key, num(1));
    CHECK(ctx.has(key));
    disposer.dispose();
    CHECK(!ctx.has(key));
  }

  // The compatibility view reads local values, the proxy only sees commits.
  {
    auto key = define_key("viewed.value");
    auto view = ctx.view();
    auto proxy = ctx.proxy();
    CHECK(view.valid());
    CHECK(!view.has(key));
    ctx.set(key, num(7));
    CHECK(view.has(key));
    CHECK_EQ(view.get(key)->as_i64(), std::optional<std::int64_t>(7));
    CHECK(!proxy.has(key));
    CHECK_EQ(view.realm(), std::string("realm-main"));
    ctx.erase(key);
  }

  // fork shares the store under a new realm.
  {
    auto key = define_key("forked.value");
    Context child = ctx.fork("realm-child");
    CHECK_EQ(child.realm(), std::string("realm-child"));
    ctx.set(key, num(3));
    CHECK_EQ(child.get(key)->as_i64(), std::optional<std::int64_t>(3));
    child.set(key, num(4));
    CHECK_EQ(ctx.get(key)->as_i64(), std::optional<std::int64_t>(4));
    ctx.erase(key);
  }

  // accepts exact-match gate; empty list means ungated.
  {
    CHECK(ctx.accepts("anything"));
    ctx.set_accepted_versions({"1.0", "2.0"});
    CHECK(ctx.accepts("1.0"));
    CHECK(ctx.accepts("2.0"));
    CHECK(!ctx.accepts("1.1"));
    CHECK(!ctx.accepts(""));
    auto view = ctx.view();
    CHECK(view.accepts("2.0"));
    CHECK(!view.accepts("3.0"));
  }

  // Realm-bucketed events: same event name, different realms isolated.
  {
    Context other(runtime, bus, "realm-other");
    std::vector<std::string> seen;
    ctx.on("tick", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      seen.push_back("main");
      return std::nullopt;
    });
    other.on("tick", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      seen.push_back("other");
      return std::nullopt;
    });
    ctx.emit("tick", Value::null());
    const std::vector<std::string> expect_main = {"main"};
    CHECK(seen == expect_main);
    seen.clear();
    other.emit("tick", Value::null());
    const std::vector<std::string> expect_other = {"other"};
    CHECK(seen == expect_other);
    // Unscoped bus broadcasts reach all registered scopes.
    seen.clear();
    bus.emit("tick", Value::null());
    CHECK((seen == std::vector<std::string>{"main", "other"}));
  }

  {
    using Kind = zeta::runtime::LifecycleState::Kind;
    auto gate = define_key("@scope/package:gate");
    CHECK_EQ(gate.native().name_space, "@scope/package");
    CHECK_EQ(gate.native().name, "gate");
    int activations = 0;
    Component consumer;
    consumer.name = "gate-fiber";
    consumer.inject = {gate};
    consumer.apply = [&](Context& local, const auto&) {
      CHECK_EQ(local.require(gate), num(8));
      ++activations;
      return zeta::runtime::Effect::noop();
    };
    auto handle = ctx.use(consumer);
    CHECK(handle.state().kind == Kind::Pending);
    auto restore = ctx.set(gate, num(7));
    CHECK_EQ(activations, 0);
    CHECK(!ctx.proxy().has(gate));
    restore.dispose();
    auto release = ctx.provide(gate, num(8));
    CHECK_EQ(activations, 1);
    CHECK(handle.state().kind == Kind::Active);
    CHECK_EQ(ctx.proxy().require(gate), num(8));
    release.dispose();
    CHECK(handle.state().kind == Kind::Pending);
    CHECK_EQ(ctx.read(gate).error_code.value_or(""), "CAPABILITY_EXPIRED");
    CHECK(!handle.remove());
  }

  // Registry: comparator order, watchers, and identity-checked removal.
  {
    Registry::Options options;
    options.compose = [](const std::vector<Value>& items) -> Value {
      std::int64_t sum = 0;
      for (const auto& item : items) {
        if (auto value = item.as_i64()) sum += *value;
      }
      return Value::i64(sum);
    };
    options.fallback = Value::i64(-1);
    options.compare = [](const Value& left, const Value& right) {
      return static_cast<int>(*left.as_i64() - *right.as_i64());
    };
    options.version = 2;
    options.realm_symbol = zeta::runtime::make_realm("registry");
    auto registry = define_registry("numbers", options);
    CHECK_EQ(registry.version(), 2u);
    CHECK_EQ(registry.realm_symbol(), options.realm_symbol);
    int notifications = 0;
    auto stop = registry.watch([&](Registry&) { ++notifications; });
    auto three = contribute(registry, num(3));
    auto one = contribute(registry, num(1));
    auto two = contribute(registry, num(2));
    auto items = registry.contributions();
    CHECK_EQ(items.size(), std::size_t{3});
    CHECK_EQ(items[0].as_i64(), std::optional<std::int64_t>(1));
    CHECK_EQ(items[1].as_i64(), std::optional<std::int64_t>(2));
    CHECK_EQ(items[2].as_i64(), std::optional<std::int64_t>(3));
    CHECK_EQ(resolve_registry(registry).as_i64(),
             std::optional<std::int64_t>(6));
    CHECK_EQ(notifications, 3);
    one.dispose();
    CHECK_EQ(registry.contributions().size(), std::size_t{2});
    CHECK_EQ(notifications, 4);
    one.dispose();
    CHECK_EQ(notifications, 4);
    stop.dispose();
    two.dispose();
    CHECK_EQ(notifications, 4);
    three.dispose();
    CHECK(registry.contributions().empty());
  }

  // Registry: compose failures fall back and are recorded; watcher
  // failures are recorded without escaping.
  {
    Registry::Options options;
    options.compose = [](const std::vector<Value>&) -> Value {
      throw std::runtime_error("compose-boom");
    };
    options.fallback = Value::string("fallback");
    auto registry = define_registry("boom", options);
    auto stop = registry.watch(
        [](Registry&) { throw std::runtime_error("watch-boom"); });
    auto contributed = contribute(registry, num(1));
    CHECK_EQ(registry.errors().size(), std::size_t{1});
    CHECK_EQ(registry.errors()[0], std::string("watch-boom"));
    auto resolved = resolve_registry(registry);
    CHECK_EQ(*resolved.as_string(), std::string("fallback"));
    CHECK_EQ(registry.error_count(), std::size_t{2});
    stop.dispose();
    contributed.dispose();
  }

  {
    auto root = create_context();
    auto a = define_key("scope/service", "::a:", KeyOptions{{}, true});
    auto b = define_key("@scope/service:b");
    CHECK_EQ(a.description(), "@scope/service:a");
    CHECK(a.native().commutative.value_or(false));
    root.provide(a, num(1));
    root.provide(b, num(2));
    auto first = root.isolate(a);
    auto second = root.isolate(a);
    CHECK(first.realm_id() != second.realm_id());
    CHECK_EQ(first.read(a).error_code.value_or(""), "INACTIVE_ACCESS");
    CHECK_EQ(first.require(b), num(2));
    first.provide(a, num(3));
    CHECK(!second.has(a));
    CHECK_EQ(first.require(a), num(3));
    CHECK_EQ(root.require(a), num(1));
    bool duplicate = false;
    try { root.provide(a, num(4)); } catch (const std::exception& e) {
      duplicate = std::string(e.what()).starts_with("PROVIDER_DUPLICATE");
    }
    CHECK(duplicate);
    auto shared = root.isolate(a, first.realm_id());
    int calls = 0;
    auto off = on(shared, "tick", [&](const auto&) { ++calls; });
    first.emit("tick");
    second.emit("tick");
    CHECK_EQ(calls, 1);
    off.dispose();
    first.emit("tick");
    CHECK_EQ(calls, 1);
    auto child = root.intercept(b, [](const auto& v) { return num(*v.as_i64() * 2); });
    CHECK_EQ(child.require(b), num(4));
    child.on("tick", [&](const auto&) { ++calls; });
    root.emit("tick");
    CHECK_EQ(calls, 2);
    CHECK(!child.dispose());
    root.emit("tick");
    CHECK_EQ(calls, 2);
    CHECK(!root.dispose());
    CHECK(first.disposed());
    bool late = false;
    try { first.notify(); } catch (const std::exception& e) {
      late = std::string(e.what()) == "CONTEXT_DISPOSED";
    }
    CHECK(late);
    CHECK(!first.get(a));
    CHECK_EQ(first.read(a).error_code.value_or(""), "INACTIVE_ACCESS");
  }
  {
    auto root = create_context();
    auto key = define_key("scope/test:service");
    bool valid = true;
    Component provider;
    provider.name = "provider";
    provider.version = "1";
    provider.provide = {key};
    provider.apply = [&](Context& local, const auto& config) {
      local.provide(key, config.value(), {[&] { return valid; }, [](const auto& metadata) {
        return metadata.find("allow") != nullptr;
      }});
      CHECK_EQ(local.require(key), config.value());
      return zeta::runtime::Effect::noop();
    };
    auto owner = root.use(provider, num(1));
    CHECK_EQ(create_compat_accessor(root).registry_get(key), num(1));
    auto no = root.intercept(key, Value::object({}));
    CHECK_EQ(no.read(key).error_code.value_or(""), "CAPABILITY_EXPIRED");
    auto yes = root.intercept(key, Value::object({{"allow", num(1)}}));
    CHECK_EQ(yes.require(key), num(1));
    int calls = 0;
    Component consumer;
    consumer.name = "consumer";
    consumer.inject = {key};
    consumer.accepts = {{"service", "1"}, {key.description(), "2"}};
    consumer.apply = [&](Context&, const auto&) { ++calls; return zeta::runtime::Effect::noop(); };
    auto failed = root.use(consumer);
    CHECK(failed.state().error.starts_with("VERSION_MISMATCH"));
    CHECK_EQ(calls, 0);
    consumer.accepts.erase(key.description());
    auto ok = root.use(consumer);
    CHECK_EQ(calls, 1);
    CHECK(!owner.update(num(2)));
    CHECK_EQ(owner.revision(), 1u);
    CHECK_EQ(root.require(key), num(2));
    CHECK_EQ(calls, 2);
    auto transition = root.notify();
    CHECK(transition.error.has_value());
    if (transition.error) {
      auto messages = zeta::runtime::flatten_effect_errors(*transition.error);
      CHECK_EQ(messages.size(), 1u);
      CHECK(messages.front().starts_with("FIBER_GUARD_TIMEOUT"));
    }
    valid = false;
    CHECK(root.notify(std::vector{key}).ok());
    CHECK(ok.state().kind == zeta::runtime::LifecycleState::Kind::Pending);
    CHECK_EQ(root.read(key).error_code.value_or(""), "CAPABILITY_EXPIRED");
    CHECK(!root.dispose());
  }
  {
    auto root = create_context();
    Component component;
    component.name = "teardown";
    component.apply = [](Context& local, const auto&) {
      for (auto label : {"first", "second"}) {
        local.effect([label](Context&) {
          return zeta::runtime::Effect::disposer([label] {
            return zeta::runtime::make_effect_error(label);
          });
        });
      }
      return zeta::runtime::Effect::noop();
    };
    root.use(component);
    auto error = root.dispose();
    CHECK(error.has_value());
    CHECK_EQ(error->children.size(), 2u);
    CHECK(!root.dispose());
  }
  {
    auto root = create_context();
    auto key = define_key("@scope/test:compat");
    auto compat = create_compat_accessor(root);
    bool denied = false;
    try { (void)compat[key]; } catch (const zeta::runtime::ReflectAccessException& e) {
      denied = e.code() == "UNDECLARED_ACCESS";
    }
    CHECK(denied);
    auto release = root.provide(key, num(1));
    CHECK_EQ(compat[key], num(1));
    auto restore = root.proxy().set(key, num(2));
    CHECK_EQ(compat[key], num(1));
    restore();
    release.dispose();
  }
  {
    std::promise<void> started, finish;
    auto gate = finish.get_future();
    auto root = create_context();
    Component component;
    component.name = "barrier";
    component.apply = [&](Context&, const auto&) {
      return zeta::runtime::Effect::disposer([&] {
        started.set_value();
        gate.wait();
        return std::nullopt;
      });
    };
    auto handle = root.use(component);
    auto removing = std::async(std::launch::async, [&] { return handle.remove(); });
    started.get_future().wait();
    CHECK(removing.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
    finish.set_value();
    CHECK(!removing.get());
    CHECK(handle.state().kind == zeta::runtime::LifecycleState::Kind::Disposed);
    CHECK(!root.dispose());
  }
  {
    auto root = create_context();
    auto key = define_key("@scope/test:removed");
    auto service = root.provide(key, num(1));
    int calls = 0;
    ContextView saved;
    Component component;
    component.inject = {key};
    component.apply = [&](Context& local, const auto&) {
      saved = local.proxy();
      local.on("tick", [&](const Value&) { ++calls; });
      return zeta::runtime::Effect::noop();
    };
    auto handle = root.use(component);
    CHECK(saved.has(key));
    root.emit("tick");
    CHECK_EQ(calls, 1);
    CHECK(!handle.remove());
    root.emit("tick");
    CHECK_EQ(calls, 1);
    CHECK(!saved.has(key));
    CHECK(!root.dispose());
  }
  {
    auto root = create_context();
    auto key = define_key("@scope/test:reload-race");
    Component provider;
    provider.provide = {key};
    provider.apply = [&](Context& local, const auto& config) {
      local.provide(key, *config);
      return zeta::runtime::Effect::noop();
    };
    auto source = root.use(provider, num(1));
    std::promise<void> reloading, release;
    auto barrier = release.get_future();
    std::vector<Value> reads;
    Component consumer;
    consumer.inject = {key};
    consumer.async_apply = [&](Context& local, const auto&) {
      reads.push_back(local.require(key));
      if (reads.size() == 2) {
        return std::async(std::launch::async, [&] {
          reloading.set_value();
          barrier.wait();
          reads.push_back(local.require(key));
          return zeta::runtime::Effect::noop();
        });
      }
      std::promise<zeta::runtime::Effect> ready;
      ready.set_value(zeta::runtime::Effect::noop());
      return ready.get_future();
    };
    auto sink = root.use(consumer);
    CHECK_EQ(reads.size(), 1u);
    CHECK(sink.state().kind == zeta::runtime::LifecycleState::Kind::Loading);
    auto update = std::async(std::launch::async, [&] { return source.update(num(2)); });
    auto entered = reloading.get_future().wait_for(std::chrono::seconds(2));
    CHECK(entered == std::future_status::ready);
    if (entered == std::future_status::ready) {
      CHECK(sink.state().kind == zeta::runtime::LifecycleState::Kind::Loading);
      CHECK_EQ(reads.at(1), num(1));
    }
    auto visible = std::async(std::launch::async, [&] { return root.require(key); });
    CHECK(visible.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    release.set_value();
    CHECK_EQ(visible.get(), num(2));
    CHECK(!update.get());
    CHECK(root.notify(std::vector{key}).ok());
    CHECK(sink.state().kind == zeta::runtime::LifecycleState::Kind::Active);
    CHECK((reads == std::vector<Value>{num(1), num(1), num(1)}));
    auto committed = zeta::runtime::view_get(sink.state().committed, key.native());
    CHECK(committed && committed->value == num(2));
    CHECK(!root.dispose());
  }
  {
    std::vector<std::string> uids;
    int disposals = 0;
    auto root = create_context();
    Component child;
    child.apply = [&](Context&, const auto&) {
      return zeta::runtime::Effect::disposer([&] { ++disposals; return std::nullopt; });
    };
    Component parent;
    parent.apply = [&](Context& local, const auto&) {
      uids.push_back(local.use(child).uid());
      return zeta::runtime::Effect::noop();
    };
    auto fiber = root.use(parent);
    CHECK(!fiber.update());
    CHECK_EQ(disposals, 1);
    CHECK_EQ(uids.size(), 2u);
    CHECK(uids.front() != uids.back());
    CHECK(!fiber.remove());
    CHECK_EQ(disposals, 2);
    CHECK(!root.dispose());
  }
  {
    struct Observer : zeta::runtime::EffectObserver {
      std::vector<std::shared_ptr<zeta::runtime::EffectMeta>> entries;
      void emit(std::shared_ptr<zeta::runtime::EffectMeta> meta) override {
        entries.push_back(meta);
        throw std::runtime_error("observer failed");
      }
    } a, b;
    auto first = create_context({"a", &a, {}});
    auto second = create_context({"b", &b, {}});
    int count = 0;
    first.effect([&](Context& local) {
      local.effect([&](Context&) {
        return zeta::runtime::Effect::disposer([&] { ++count; return std::nullopt; });
      }, "child");
      return zeta::runtime::Effect::noop();
    }, "parent");
    second.effect([](Context&) { return zeta::runtime::Effect::noop(); }, "b-only");
    CHECK(!first.dispose());
    CHECK(!second.dispose());
    CHECK_EQ(count, 1);
    CHECK_EQ(a.entries.size(), 1u);
    CHECK_EQ(a.entries.at(0)->label, "parent");
    CHECK_EQ(a.entries.at(0)->fiber_uid, first.uid());
    CHECK_EQ(a.entries.at(0)->children.at(0)->label, "child");
    CHECK_EQ(b.entries.at(0)->label, "b-only");
  }
  {
    auto root = create_context();
    auto key = define_key("scope/test:generation");
    auto release = root.provide(key, num(5));
    int calls = 0;
    Component consumer;
    consumer.inject = {key};
    consumer.apply = [&](Context& local, const auto&) {
      CHECK_EQ(local.require(key), num(5));
      ++calls;
      return zeta::runtime::Effect::noop();
    };
    auto handle = root.use(consumer);
    auto before = zeta::runtime::view_get(handle.state().committed, key.native());
    release.dispose();
    root.provide(key, num(5));
    CHECK(root.notify(std::vector{key}).ok());
    auto after = zeta::runtime::view_get(handle.state().committed, key.native());
    CHECK(before && after && after->generation > before->generation);
    CHECK_EQ(calls, 2);
    CHECK(!root.dispose());
  }
  return zftest::finish();
}