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
    CHECK_EQ(first.description(), std::string("feature.flag"));
    CHECK_EQ(first.name(), std::string("@feature.flag"));
    auto namespaced = define_key("flag", "zeta");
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

  // provide/Disposer restores the previous binding, identity-checked.
  {
    auto key = define_key("provided.value");
    ctx.set(key, num(10));
    auto disposer = ctx.provide(key, num(20));
    CHECK_EQ(ctx.get(key)->as_i64(), std::optional<std::int64_t>(20));
    disposer.dispose();
    CHECK(disposer.disposed());
    CHECK_EQ(ctx.get(key)->as_i64(), std::optional<std::int64_t>(10));
    disposer.dispose();
    CHECK_EQ(ctx.get(key)->as_i64(), std::optional<std::int64_t>(10));

    // A later overwrite is not undone by the stale disposer.
    auto stale = ctx.provide(key, num(30));
    ctx.set(key, num(40));
    stale.dispose();
    CHECK_EQ(ctx.get(key)->as_i64(), std::optional<std::int64_t>(40));
    ctx.erase(key);
  }
  {
    // provide on an absent key erases on dispose.
    auto key = define_key("provided.absent");
    auto disposer = ctx.provide(key, num(1));
    CHECK(ctx.has(key));
    disposer.dispose();
    CHECK(!ctx.has(key));
  }

  // view/proxy are live read-throughs of the parent binding.
  {
    auto key = define_key("viewed.value");
    auto view = ctx.view();
    auto proxy = ctx.proxy();
    CHECK(view.valid());
    CHECK(!view.has(key));
    ctx.set(key, num(7));
    CHECK(view.has(key));
    CHECK_EQ(view.get(key)->as_i64(), std::optional<std::int64_t>(7));
    CHECK_EQ(proxy.get(key)->as_i64(), std::optional<std::int64_t>(7));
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
    // Direct bus emission without scope reaches neither realm bucket.
    seen.clear();
    bus.emit("tick", Value::null());
    CHECK(seen.empty());
  }

  // Coeffect mirror: context writes drive runtime fiber activation.
  {
    auto gate_key = define_key("fiber.gate");
    int activations = 0;
    zeta::runtime::FiberSpec spec;
    spec.name = "gate-fiber";
    spec.requirements.push_back(
        zeta::runtime::Requirement::present(ctx.coeffect_name(gate_key)));
    spec.on_activate = [&](zeta::runtime::FiberContext&) { ++activations; };
    auto added = runtime.add_fiber(spec);
    CHECK(added.ok());
    CHECK_EQ(activations, 0);
    ctx.set(gate_key, Value::boolean(true));
    CHECK_EQ(activations, 1);
    ctx.erase(gate_key);
    auto disposer = ctx.provide(gate_key, Value::boolean(true));
    CHECK_EQ(activations, 2);
    disposer.dispose();
    CHECK(!ctx.has(gate_key));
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
    auto registry = define_registry("numbers", options);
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

  return zftest::finish();
}