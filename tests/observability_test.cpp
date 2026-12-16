#include "test_framework.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "zeta/framework/observability.hpp"

using namespace zeta::framework;

int main() {
  Observability facade;
  facade.set_minimum_level(zeta::runtime::LogLevel::Trace);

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
    auto old_sink = facade.memory_sink();
    const std::size_t memory_before = old_sink->size();
    facade.set_sink(custom);
    // Single source of truth: memory_sink() follows the current sink.
    CHECK(facade.memory_sink() == custom);
    facade.info("test", "only-custom");
    CHECK_EQ(custom->size(), std::size_t{1});
    CHECK_EQ(old_sink->size(), memory_before);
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
    // Emitting an event writes no log record.
    CHECK_EQ(facade.log_count(), logs_before);
    CHECK(facade.unsubscribe(token1));
    CHECK(!facade.unsubscribe(token1));
    facade.emit_event("app.started", payload);
    CHECK_EQ(seen.size(), std::size_t{3});
    CHECK(facade.unsubscribe(token2));
    CHECK(facade.unsubscribe(token3));
    facade.emit_event("app.started", payload);
    CHECK_EQ(seen.size(), std::size_t{3});
  }

  // Default minimum level is Debug: trace is dropped until enabled.
  {
    Observability fresh;
    CHECK(fresh.minimum_level() == zeta::runtime::LogLevel::Debug);
    fresh.trace("t", "dropped-by-default");
    CHECK_EQ(fresh.log_count(), std::size_t{0});
    fresh.debug("t", "kept");
    CHECK_EQ(fresh.log_count(), std::size_t{1});
  }

  // Redaction rules run in order on message and field strings.
  {
    Observability redacted;
    redacted.set_redact_rules({
        {"secret", "***", false},
        {"(token=)(\\S+)", "$1[redacted]", true}});
    CHECK_EQ(redacted.redact_rule_count(), std::size_t{2});
    redacted.info("t", "my secret token=abc123",
                  Value::object({{"pw", Value::string("secret")},
                                   {"nested", Value::object({{"tok", Value::string("token=xyz")}})}}));
    auto records = redacted.records();
    CHECK_EQ(records.size(), std::size_t{1});
    if (!records.empty()) {
      CHECK_EQ(records[0].message, std::string("my *** token=[redacted]"));
      const Value* pw = records[0].fields.find("pw");
      CHECK(pw != nullptr && pw->is_string());
      if (pw != nullptr && pw->is_string()) CHECK_EQ(*pw->as_string(), std::string("***"));
      const Value* nested = records[0].fields.find("nested");
      CHECK(nested != nullptr);
      if (nested != nullptr) {
        const Value* tok = nested->find("tok");
        CHECK(tok != nullptr && tok->is_string());
        if (tok != nullptr && tok->is_string()) {
          CHECK_EQ(*tok->as_string(), std::string("token=[redacted]"));
        }
      }
    }
    CHECK(!redacted.set_redact_rules({{"(unclosed", "x", true}}));
    CHECK_EQ(redacted.redact_rule_count(), std::size_t{2});
  }

  // for_fiber stamps identity; log_messages reconstructs it.
  {
    Observability scoped_facade;
    auto scoped = scoped_facade.for_fiber("fiber-7", "run-3");
    scoped.info("cat", "scoped message",
                Value::object({{"k", Value::i64(5)}}));
    auto messages = scoped_facade.log_messages();
    CHECK_EQ(messages.size(), std::size_t{1});
    if (!messages.empty()) {
      CHECK_EQ(messages[0].fiber_uid, std::string("fiber-7"));
      CHECK_EQ(messages[0].run_id, std::string("run-3"));
      CHECK_EQ(messages[0].message, std::string("scoped message"));
      const Value* k = messages[0].fields.find("k");
      CHECK(k != nullptr && k->is_i64());
      CHECK(messages[0].fields.find("$fiberUid") == nullptr);
    }
  }

  // Sink single-source-of-truth after set_sink to a file sink.
  {
    const auto path = std::filesystem::temp_directory_path() /
                      "zeta-framework-observability-sink.log";
    std::error_code ec;
    std::filesystem::remove(path, ec);
    Observability routed;
    auto resolved = resolve_log_sink("file:" + path.generic_string());
    CHECK_EQ(resolved.kind, std::string("file"));
    routed.set_sink(resolved.sink);
    CHECK(routed.memory_sink() == nullptr);
    CHECK_EQ(routed.log_count(), std::size_t{0});
    routed.info("t", "to-file");
    std::ifstream in(path);
    const std::string content((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    CHECK(content.find("to-file") != std::string::npos);
    std::filesystem::remove(path, ec);
  }

  // Sink resolution: memory default and OTLP file fallback.
  {
    auto memory = resolve_log_sink("");
    CHECK_EQ(memory.kind, std::string("memory"));
    const auto fallback = std::filesystem::temp_directory_path() /
                          "zeta-framework-observability-fallback.log";
    std::error_code ec;
    std::filesystem::remove(fallback, ec);
    auto otlp = resolve_log_sink("otlp:https://example.invalid/v1",
                                 fallback.generic_string());
    CHECK_EQ(otlp.kind, std::string("file-fallback"));
    bool threw = false;
    try {
      (void)resolve_log_sink("nonsense-spec");
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
      (void)resolve_log_sink("otlp:https://example.invalid/v1");
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
    std::filesystem::remove(fallback, ec);
  }

  // Facade event isolation: a throwing subscriber neither escapes
  // nor blocks later subscribers, and no log record is written.
  {
    Observability isolated;
    int calls = 0;
    isolated.subscribe("boom", [&](const std::string&, const Value&) {
      ++calls;
      throw std::runtime_error("subscriber failed");
    });
    isolated.subscribe("boom", [&](const std::string&, const Value&) { ++calls; });
    const std::size_t before = isolated.log_count();
    auto outcome = isolated.emit_event("boom", Value::object({}));
    CHECK_EQ(calls, 2);
    CHECK_EQ(outcome.errors.size(), std::size_t{1});
    CHECK_EQ(isolated.log_count(), before);
  }

  // Default redaction covers credentials, bearer tokens and sk- keys.
  {
    const auto& defaults = default_redact_rules();
    CHECK_EQ(defaults.size(), std::size_t{3});
    CHECK_EQ(redact_sensitive("api_key=abcdef"), std::string("api_key=<redacted>"));
    CHECK_EQ(redact_sensitive("Bearer abc.def-123"),
             std::string("Bearer <redacted>"));
    // The key/value rule wins first for an Authorization header, as in
    // the TS default rule order.
    CHECK_EQ(redact_sensitive("Authorization: Bearer abc.def-123"),
             std::string("Authorization=<redacted> abc.def-123"));
    CHECK_EQ(redact_sensitive("key sk-1234567890abcdefXYZ"),
             std::string("key [REDACTED]"));
    CHECK_EQ(redact_sensitive("nothing sensitive"),
             std::string("nothing sensitive"));
    CHECK_EQ(redact_sensitive("value abc", {{"abc", "xyz", false}}),
             std::string("value xyz"));
  }

  // RedactorPlugin installs rules and restores the previous set on
  // disposal; credential-bearing labels are rejected.
  {
    Observability plugin_facade;
    RedactorPlugin plugin;
    auto installed = plugin.install(plugin_facade);
    CHECK_EQ(plugin_facade.redact_rule_count(), std::size_t{3});
    plugin_facade.info("t", "password=hunter2");
    auto messages = plugin_facade.log_messages();
    CHECK_EQ(messages.size(), std::size_t{1});
    if (!messages.empty()) {
      CHECK_EQ(messages[0].message, std::string("password=<redacted>"));
    }
    installed.dispose();
    CHECK_EQ(plugin_facade.redact_rule_count(), std::size_t{0});
    bool threw = false;
    try {
      plugin.assert_no_credential_in_labels({{"api_key", "x"}});
    } catch (const std::runtime_error&) {
      threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
      plugin.assert_no_credential_in_labels({{"label", "sk-abcdefghijklmnop"}});
    } catch (const std::runtime_error&) {
      threw = true;
    }
    CHECK(threw);
    plugin.assert_no_credential_in_labels({{"label", "ordinary"}});
  }

  // Line formatting and lazy run ids.
  {
    LogMessage message;
    message.fiber_uid = "fiber-1";
    message.run_id = "run-1";
    message.level = zeta::runtime::LogLevel::Warn;
    message.category = "cat";
    message.message = "the message";
    const auto line = format_log_line(message, 42);
    CHECK(line.find("42 warn run-1 fiber=fiber-1 category=cat the message") !=
          std::string::npos);
    int made = 0;
    auto id = lazy_run_id([&] { ++made; return "made-" + std::to_string(made); });
    CHECK_EQ(id(), std::string("made-1"));
    CHECK_EQ(id(), std::string("made-1"));
    CHECK_EQ(made, 1);
  }

  // Effect metadata flattens to path-addressed spans.
  {
    EffectMeta root;
    root.label = "root";
    EffectMeta child_a;
    child_a.label = "a";
    EffectMeta grandchild;
    grandchild.label = "a1";
    child_a.children.push_back(grandchild);
    EffectMeta child_b;
    child_b.label = "b";
    root.children = {child_a, child_b};
    auto spans = spans_from_effect_meta(root);
    CHECK_EQ(spans.size(), std::size_t{4});
    CHECK_EQ(spans[0].span_id, std::string("0"));
    CHECK(!spans[0].parent_id.has_value());
    CHECK_EQ(spans[1].span_id, std::string("0.0"));
    CHECK_EQ(*spans[1].parent_id, std::string("0"));
    CHECK_EQ(spans[2].span_id, std::string("0.0.0"));
    CHECK_EQ(*spans[2].parent_id, std::string("0.0"));
    CHECK_EQ(spans[3].span_id, std::string("0.1"));
    CHECK_EQ(spans[3].name, std::string("b"));
  }

  // EffectBridge isolates handler exceptions and supports removal;
  // the active bridge is restorable.
  {
    auto bridge = std::make_shared<EffectBridge>();
    int calls = 0;
    auto stop = bridge->on_effect([&](const EffectMeta&) {
      ++calls;
      throw std::runtime_error("handler failed");
    });
    bridge->on_effect([&](const EffectMeta&) { ++calls; });
    EffectMeta meta;
    meta.label = "x";
    bridge->emit(meta);
    CHECK_EQ(calls, 2);
    stop();
    bridge->emit(meta);
    CHECK_EQ(calls, 3);

    CHECK(active_effect_bridge() == nullptr);
    auto restore = set_active_effect_bridge(bridge);
    CHECK(active_effect_bridge() == bridge);
    restore();
    CHECK(active_effect_bridge() == nullptr);
    restore();
    CHECK(active_effect_bridge() == nullptr);
  }

  // TS-shaped sink resolution: unreachable endpoint -> file;
  // reachable endpoint -> OTLP sink with file fallback on failure.
  {
    zeta::runtime::LogRecord record;
    record.message = "resolved";
    auto file = std::make_shared<zeta::runtime::MemorySink>();

    LogSinkOptions unreachable;
    unreachable.endpoint = "not a url";
    unreachable.file = file;
    auto file_only = resolve_log_sink(unreachable);
    CHECK_EQ(file_only.mode, std::string("file"));
    file_only.sink->emit(record);
    CHECK_EQ(file->size(), std::size_t{1});

    auto exporter = std::make_shared<zeta::runtime::MemorySink>();
    LogSinkOptions reachable;
    reachable.endpoint = "https://example.invalid/v1/logs";
    reachable.exporter = exporter;
    reachable.file = file;
    auto otlp = resolve_log_sink(reachable);
    CHECK_EQ(otlp.mode, std::string("otlp"));
    otlp.sink->emit(record);
    CHECK_EQ(exporter->size(), std::size_t{1});
    CHECK_EQ(file->size(), std::size_t{1});

    class ThrowingSink : public zeta::runtime::LogSink {
     public:
      void emit(const zeta::runtime::LogRecord&) override {
        throw std::runtime_error("export failed");
      }
    };
    reachable.exporter = std::make_shared<ThrowingSink>();
    auto fallback = resolve_log_sink(reachable);
    fallback.sink->emit(record);
    CHECK_EQ(file->size(), std::size_t{2});
  }

  return zftest::finish();
}