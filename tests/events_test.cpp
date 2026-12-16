#include "test_framework.hpp"

#include <future>
#include <stdexcept>

#include "zeta/framework/events.hpp"

using namespace zeta::framework;

namespace {

Value num(std::int64_t n) { return Value::i64(n); }

}  // namespace

int main() {
  CHECK_EQ(std::string(emit_mode_name(EmitMode::Emit)), std::string("emit"));
  CHECK_EQ(std::string(emit_mode_name(EmitMode::Parallel)), std::string("parallel"));
  CHECK_EQ(std::string(emit_mode_name(EmitMode::Serial)), std::string("serial"));
  CHECK_EQ(std::string(emit_mode_name(EmitMode::Bail)), std::string("bail"));
  CHECK_EQ(std::string(emit_mode_name(EmitMode::Waterfall)), std::string("waterfall"));

  // Emit: registration order, results collected, exceptions isolated.
  {
    EventBus bus;
    std::vector<int> order;
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(1);
      return num(1);
    });
    const auto throwing = bus.on(
        "e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
          order.push_back(2);
          throw std::runtime_error("boom-2");
        });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(3);
      return num(3);
    });
    auto result = bus.emit("e", Value::null());
    const std::vector<int> expect_order = {1, 2, 3};
    CHECK(order == expect_order);
    CHECK_EQ(result.results.size(), std::size_t{2});
    CHECK_EQ(result.errors.size(), std::size_t{1});
    if (!result.errors.empty()) {
      CHECK_EQ(result.errors[0].token, throwing);
      CHECK_EQ(result.errors[0].message, std::string("boom-2"));
    }
    CHECK(!result.ok());
  }

  // Serial stops at the first throwing listener.
  {
    EventBus bus;
    std::vector<int> order;
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(1);
      throw std::runtime_error("serial-stop");
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(2);
      return num(2);
    });
    auto result = bus.serial("e", Value::null());
    const std::vector<int> expect_order = {1};
    CHECK(order == expect_order);
    CHECK_EQ(result.errors.size(), std::size_t{1});
    CHECK(result.results.empty());
  }

  // Serial stops at the first defined return value.
  {
    EventBus bus;
    std::vector<int> order;
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(1);
      return std::nullopt;
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(2);
      return num(22);
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(3);
      return num(33);
    });
    auto result = bus.serial("e", Value::null());
    const std::vector<int> expect_order = {1, 2};
    CHECK(order == expect_order);
    CHECK(result.value.has_value());
    if (result.value) CHECK_EQ(result.value->as_i64(), std::optional<std::int64_t>(22));
    CHECK_EQ(result.results.size(), std::size_t{1});
  }

  // Parallel runs every listener and aggregates errors.
  {
    EventBus bus;
    int calls = 0;
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      ++calls;
      throw std::runtime_error("p1");
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      ++calls;
      return num(9);
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      ++calls;
      throw std::runtime_error("p2");
    });
    auto result = bus.parallel("e", Value::null());
    CHECK_EQ(calls, 3);
    CHECK_EQ(result.errors.size(), std::size_t{2});
    CHECK_EQ(result.results.size(), std::size_t{1});
  }

  // Bail: first defined return wins and stops the chain.
  {
    EventBus bus;
    std::vector<int> order;
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(1);
      return std::nullopt;
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(2);
      return num(22);
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(3);
      return num(33);
    });
    auto result = bus.bail("e", Value::null());
    const std::vector<int> expect_order = {1, 2};
    CHECK(order == expect_order);
    CHECK(result.value.has_value());
    if (result.value) CHECK_EQ(result.value->as_i64(), std::optional<std::int64_t>(22));
    CHECK(result.ok());
  }
  {
    EventBus bus;
    bus.on("e", [](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      return std::nullopt;
    });
    auto result = bus.bail("e", Value::null());
    CHECK(!result.value.has_value());
    CHECK(!result.bailed);
    CHECK(result.ok());
  }
  {
    // false and null keep the chain going; the first real value bails.
    EventBus bus;
    std::vector<int> order;
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(1);
      return Value::boolean(false);
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(2);
      return Value::null();
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(3);
      return num(7);
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(4);
      return num(8);
    });
    auto result = bus.bail("e", Value::null());
    const std::vector<int> expect_order = {1, 2, 3};
    CHECK(order == expect_order);
    CHECK(result.bailed);
    if (result.value) CHECK_EQ(result.value->as_i64(), std::optional<std::int64_t>(7));
  }
  {
    // A throwing listener stops the bail chain.
    EventBus bus;
    std::vector<int> order;
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(1);
      throw std::runtime_error("bail-boom");
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(2);
      return num(2);
    });
    auto result = bus.bail("e", Value::null());
    const std::vector<int> expect_order = {1};
    CHECK(order == expect_order);
    CHECK_EQ(result.errors.size(), std::size_t{1});
    CHECK(!result.bailed);
  }

  // Waterfall: next() replaces the payload for the remaining listeners;
  // listener return values do not short-circuit and the final payload is
  // the result.
  {
    EventBus bus;
    std::vector<int> order;
    bus.on("e", [&](const Value& payload, const EventBus::NextFn& next) -> std::optional<Value> {
      order.push_back(1);
      CHECK_EQ(payload.as_i64(), std::optional<std::int64_t>(1));
      next(num(5));
      return num(999);  // ignored in waterfall
    });
    bus.on("e", [&](const Value& payload, const EventBus::NextFn&) -> std::optional<Value> {
      order.push_back(2);
      CHECK_EQ(payload.as_i64(), std::optional<std::int64_t>(5));
      return std::nullopt;
    });
    bus.on("e", [&](const Value& payload, const EventBus::NextFn& next) -> std::optional<Value> {
      order.push_back(3);
      CHECK_EQ(payload.as_i64(), std::optional<std::int64_t>(5));
      next(num(9));
      return std::nullopt;
    });
    auto result = bus.waterfall("e", num(1));
    const std::vector<int> expect_order = {1, 2, 3};
    CHECK(order == expect_order);
    CHECK(result.ok());
    CHECK(result.value.has_value());
    if (result.value) CHECK_EQ(result.value->as_i64(), std::optional<std::int64_t>(9));
  }

  // Waterfall: second next() is an error and aborts the chain.
  {
    EventBus bus;
    int downstream_calls = 0;
    bus.on("e", [&](const Value& payload, const EventBus::NextFn& next) -> std::optional<Value> {
      next(payload);
      next(payload);
      return std::nullopt;
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      ++downstream_calls;
      return std::nullopt;
    });
    auto result = bus.waterfall("e", Value::null());
    // The second next() throws inside the first listener, aborting the
    // chain before the downstream listener runs.
    CHECK_EQ(downstream_calls, 0);
    CHECK_EQ(result.errors.size(), std::size_t{1});
    if (!result.errors.empty()) {
      CHECK(result.errors[0].message.find("more than once") != std::string::npos);
    }
  }

  // Waterfall: a throwing listener aborts the chain.
  {
    EventBus bus;
    int calls = 0;
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      ++calls;
      throw std::runtime_error("wf-boom");
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      ++calls;
      return std::nullopt;
    });
    auto result = bus.waterfall("e", Value::null());
    CHECK_EQ(calls, 1);
    CHECK_EQ(result.errors.size(), std::size_t{1});
  }

  // next() outside waterfall is the calling listener's error only.
  {
    EventBus bus;
    int calls = 0;
    bus.on("e", [&](const Value& payload, const EventBus::NextFn& next) -> std::optional<Value> {
      ++calls;
      return next(payload);
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      ++calls;
      return num(3);
    });
    auto result = bus.emit("e", Value::null());
    CHECK_EQ(calls, 2);
    CHECK_EQ(result.errors.size(), std::size_t{1});
    CHECK(result.errors[0].message.find("waterfall") != std::string::npos);
    CHECK_EQ(result.results.size(), std::size_t{1});
  }

  // Scope filtering: scoped listeners only run for their scope.
  {
    EventBus bus;
    std::vector<std::string> seen;
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      seen.push_back("wild");
      return std::nullopt;
    });
    bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      seen.push_back("scope-a");
      return std::nullopt;
    }, "a");
    bus.emit("e", Value::null(), "b");
    const std::vector<std::string> expect_b = {};
    CHECK(seen == expect_b);
    seen.clear();
    bus.emit("e", Value::null(), "a");
    const std::vector<std::string> expect_a = {"scope-a"};
    CHECK(seen == expect_a);
    seen.clear();
    bus.emit("e", Value::null());
    const std::vector<std::string> all = {"wild", "scope-a"};
    CHECK(seen == all);

    CHECK_EQ(bus.listener_count("e"), std::size_t{2});
    CHECK_EQ(bus.total_listeners(), std::size_t{2});
  }

  // off() removes exactly one listener.
  {
    EventBus bus;
    int calls = 0;
    const auto token = bus.on("e", [&](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      ++calls;
      return std::nullopt;
    });
    CHECK(bus.off(token));
    CHECK(!bus.off(token));
    bus.emit("e", Value::null());
    CHECK_EQ(calls, 0);
    CHECK_EQ(bus.listener_count("missing"), std::size_t{0});
  }

  // emit_mode dispatches identically to the named helpers.
  {
    EventBus bus;
    bus.on("e", [](const Value&, const EventBus::NextFn&) -> std::optional<Value> {
      throw std::runtime_error("mode-check");
    });
    auto via_mode = bus.emit_mode(EmitMode::Serial, "e", Value::null());
    CHECK_EQ(via_mode.errors.size(), std::size_t{1});
    CHECK_EQ(std::string(emit_mode_name(EmitMode::Serial)), std::string("serial"));
  }

  {
    std::vector<std::string> errors;
    zeta::runtime::EffectHost host("listeners");
    EventBus bus({[&](const auto& error) { errors.push_back(error.message); },
                  [&](auto off) { return host.effect([off](auto&) {
                    return zeta::runtime::Effect::disposer(off);
                  }); }});
    std::promise<std::optional<Value>> gate;
    bus.on_async("event", [&](Value, auto) { return gate.get_future(); });
    bus.on("event", [](const Value&, const auto&) -> std::optional<Value> {
      throw std::runtime_error("sync");
    });
    bus.emit("event", num(0));
    CHECK_EQ(errors.size(), 1u);
    gate.set_exception(std::make_exception_ptr(std::runtime_error("async")));
    bus.drain();
    CHECK((errors == std::vector<std::string>{"sync", "async"}));
    CHECK(!zeta::runtime::unload_host(host));
    CHECK_EQ(bus.total_listeners(), 0u);
  }
  {
    EventBus bus;
    std::promise<std::optional<Value>> gate;
    bus.on_async("parallel", [&](Value, auto) { return gate.get_future(); });
    bus.on("parallel", [&](const auto&, const auto&) -> std::optional<Value> {
      gate.set_exception(std::make_exception_ptr(std::runtime_error("one")));
      throw std::runtime_error("two");
    });
    auto result = bus.parallel("parallel", num(1));
    CHECK_EQ(result.errors.size(), 2u);
    CHECK_EQ(result.errors.at(0).message, "one");
    CHECK_EQ(result.errors.at(1).message, "two");
    bus.on_async("zero", [](Value, auto) {
      return std::async(std::launch::async, []() -> std::optional<Value> { return num(0); });
    });
    CHECK_EQ(bus.serial("zero", num(1)).value, num(0));
    CHECK(bus.bail("zero", num(1)).bailed);
  }
  {
    auto bus = create_event_bus();
    auto scope = make_event_scope();
    int calls = 0;
    auto detach = bus->on("sync", [&](const Value&) { ++calls; return std::nullopt; },
                          DispatchOptions{scope});
    bus->emit("sync", num(1), DispatchOptions{make_event_scope()});
    CHECK_EQ(calls, 0);
    bus->emit("sync", num(1), DispatchOptions{scope});
    CHECK_EQ(calls, 1);
    bus->parallel("sync", num(1), DispatchOptions{scope});
    bus->serial("sync", num(1), DispatchOptions{scope});
    bus->bail("sync", num(1), DispatchOptions{scope});
    bus->waterfall("sync", num(1), DispatchOptions{scope});
    CHECK_EQ(calls, 5);
    detach();
    bus->emit("sync", num(1));
    CHECK_EQ(calls, 5);
    bus->on_async("pipe", [](Value input, auto next) {
      return std::async(std::launch::async, [input, next]() -> std::optional<Value> {
        next(num(*input.as_i64() + 1));
        return num(99);
      });
    });
    CHECK_EQ(bus->waterfall("pipe", num(4)).value, num(5));
  }
  return zftest::finish();
}
