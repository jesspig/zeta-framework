#include "test_framework.hpp"

#include "zeta/framework/observability.hpp"

using namespace zeta::framework;

int main() {
  Observability facade;

  // Every record flows through the facade into its sink.
  facade.info("test", "hello", Value::object({{"k", Value::i64(1)}}));
  facade.warn("test", "careful");
  facade.error("test", "broken");
  facade.trace("test", "detail");
  facade.debug("test", "debug-detail");
  CHECK_EQ(facade.log_count(), std::size_t{5});
  {
    auto records = facade.records();
    CHECK_EQ(records.size(), std::size_t{5});
    if (records.size() == 5) {
      CHECK(records[0].level == zeta::runtime::LogLevel::Info);
      CHECK_EQ(records[0].category, std::string("test"));
      CHECK_EQ(records[0].message, std::string("hello"));
      const Value* k = records[0].fields.find("k");
      CHECK(k != nullptr);
      if (k != nullptr) CHECK_EQ(k->as_i64(), std::optional<std::int64_t>(1));
      CHECK(records[1].level == zeta::runtime::LogLevel::Warn);
      CHECK(records[2].level == zeta::runtime::LogLevel::Error);
      CHECK(records[3].level == zeta::runtime::LogLevel::Trace);
      CHECK(records[4].level == zeta::runtime::LogLevel::Debug);
    }
  }

  // Level filtering happens inside the facade logger.
  facade.set_minimum_level(zeta::runtime::LogLevel::Warn);
  const std::size_t before_filter = facade.log_count();
  facade.info("test", "filtered-out");
  facade.warn("test", "passes-filter");
  CHECK_EQ(facade.log_count(), before_filter + 1);
  facade.set_minimum_level(zeta::runtime::LogLevel::Trace);

  // Swapping the sink reroutes the only channel: later records never
  // reach the previous sink.
  {
    auto custom = std::make_shared<zeta::runtime::MemorySink>();
    const std::size_t memory_before = facade.memory_sink()->size();
    facade.set_sink(custom);
    facade.info("test", "only-custom");
    CHECK_EQ(custom->size(), std::size_t{1});
    CHECK_EQ(facade.memory_sink()->size(), memory_before);
    facade.set_sink(facade.memory_sink());
  }

  // Event fan-out: matching subscribers only, payload verbatim, and
  // one facade log record per event.
  {
    std::vector<std::string> seen;
    Value last_payload;
    const auto token1 = facade.subscribe("app.started", [&](const std::string& event, const Value& payload) {
      seen.push_back("first:" + event);
      last_payload = payload;
    });
    const auto token2 = facade.subscribe("app.started", [&](const std::string& event, const Value& payload) {
      (void)payload;
      seen.push_back("second:" + event);
    });
    const auto token3 = facade.subscribe("app.stopped", [&](const std::string& event, const Value&) {
      seen.push_back("other:" + event);
    });
    const std::size_t logs_before = facade.log_count();
    Value payload = Value::object({{"version", Value::string("1.0")}});
    facade.emit_event("app.started", payload);
    CHECK_EQ(seen.size(), std::size_t{2});
    CHECK(last_payload == payload);
    CHECK_EQ(facade.log_count(), logs_before + 1);
    {
      auto records = facade.records();
      CHECK(!records.empty());
      if (!records.empty()) {
        const auto& last = records.back();
        CHECK_EQ(last.category, std::string("event"));
        CHECK_EQ(last.message, std::string("app.started"));
        CHECK(last.fields == payload);
      }
    }
    CHECK(facade.unsubscribe(token1));
    CHECK(!facade.unsubscribe(token1));
    facade.emit_event("app.started", payload);
    CHECK_EQ(seen.size(), std::size_t{3});
    CHECK(facade.unsubscribe(token2));
    CHECK(facade.unsubscribe(token3));
    facade.emit_event("app.started", payload);
    CHECK_EQ(seen.size(), std::size_t{3});
  }

  return zftest::finish();
}