#include "telemetry_io.hpp"
#include "test_framework.hpp"

#include <future>
#include "test_util.hpp"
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

  {
    auto dir = zftest_util::fresh_dir("zf-spool");
    auto path = dir / "queue.jsonl";
    FileTelemetrySpool spool(path);
    CHECK(spool.load().empty());
    auto first = spool.enqueue(Value::string("first"));
    auto second = spool.enqueue(Value::string("second"));
    CHECK(first.id != second.id);
    CHECK_EQ(spool.load(1, {first.id}).at(0).value, second.value);
    FileTelemetrySpool other(path, {}, 0);
    bool locked = false;
    try { other.load(); } catch (const std::runtime_error&) { locked = true; }
    CHECK(locked);
    spool.ack(first.id);
    spool.close();
    std::ofstream(path, std::ios::app) << "{broken";
    CHECK_EQ(other.load().size(), 1u);
    other.compact();
    CHECK_EQ(other.load().at(0).id, second.id);
    other.ack(second.id);
    other.compact();
    CHECK_EQ(std::filesystem::file_size(path), 0u);
    std::ofstream(path, std::ios::app) << "{}\n";
    bool corrupt = false;
    try { other.load(); } catch (const std::runtime_error&) { corrupt = true; }
    CHECK(corrupt);
    other.close();
    std::filesystem::remove_all(dir);
  }

  {
    auto dir = zftest_util::fresh_dir("zf-pipeline");
    auto spool = std::make_shared<FileTelemetrySpool>(dir / "pending");
    std::promise<void> entered, release;
    std::vector<std::string> failures;
    std::vector<double> waits;
    std::vector<std::size_t> batches;
    TelemetryPipelineOptions options;
    options.max_queue_size = 3;
    options.max_batch_size = 2;
    options.spool = spool;
    options.random = [] { return 0.5; };
    options.sleep = [&](double delay) { waits.push_back(delay); };
    options.on_failure = [&](const auto& failure) { failures.push_back(failure.reason); };
    options.exporter = [&](const auto& items) -> ExportResult {
      batches.push_back(items.size());
      if (batches.size() == 1) {
        entered.set_value();
        release.get_future().wait();
        return {false, true, "busy", 429, 180};
      }
      if (batches.size() == 2) return {false, false, "bad", 400};
      return {};
    };
    TelemetryPipeline pipeline(options);
    CHECK(pipeline.enqueue(Value::string("a")));
    entered.get_future().wait();
    CHECK_EQ(spool->load().size(), 1u);
    CHECK(pipeline.enqueue(Value::string("b")));
    CHECK(pipeline.enqueue(Value::string("c")));
    CHECK(!pipeline.enqueue(Value::string("d")));
    CHECK_EQ(pipeline.stats().queue_size, 3u);
    CHECK_EQ(pipeline.stats().in_flight_size, 1u);
    release.set_value();
    pipeline.shutdown();
    CHECK(!pipeline.enqueue(Value::null()));
    CHECK_EQ(waits, std::vector<double>({180}));
    CHECK_EQ(batches, std::vector<std::size_t>({1, 1, 2}));
    CHECK_EQ(failures, std::vector<std::string>({"queue_full", "export_failed", "shutdown"}));
    CHECK_EQ(spool->load().size(), 1u);
    std::vector<Value> replayed;
    options.exporter = [&](const auto& items) { replayed = items; return ExportResult{}; };
    TelemetryPipeline replay(options);
    replay.flush();
    CHECK_EQ(replayed, std::vector<Value>({Value::string("a")}));
    CHECK_EQ(std::filesystem::file_size(dir / "pending"), 0u);
    replay.shutdown();
    spool->close();
    std::filesystem::remove_all(dir);
  }

  {
    SpanContextManager manager;
    auto async = manager.run({"trace", "root"}, [&] {
      CHECK_EQ(manager.active()->span_id, "root");
      manager.run({"trace", "child"}, [&] { CHECK_EQ(manager.active()->span_id, "child"); });
      return std::async(std::launch::async, manager.bind([&] { return manager.active(); }));
    });
    CHECK(!manager.active());
    CHECK_EQ(async.get()->span_id, "root");
    SpanContextManager unavailable([]() -> bool { throw std::runtime_error("missing"); });
    CHECK(!unavailable.diagnostic().empty());
    CHECK(unavailable.run({"t", "s"}, [&] { return !unavailable.active(); }));
    auto attrs = resource_attributes({"demo", "dev", "cli", "run", "instance"});
    CHECK_EQ(attrs.size(), 5u);
    auto span = with_span_dimensions({}, {"plugin", "fiber", "tool", "realm"});
    CHECK_EQ(span.attributes.at("gen_ai.tool.name"), "tool");
    CHECK_EQ(filter_spans_by_dimension({span}, "tenantRealm", "realm").size(), 1u);
  }

  {
    EffectBridge bridge;
    std::promise<void> busy, release;
    std::vector<std::string> failures;
    SpanCollectorOptions opts;
    opts.max_pending_batches = 1;
    opts.max_recorded_spans = 2;
    opts.on_export_failure = [&](auto reason) { failures.push_back(reason); };
    opts.exporter = [&](const auto&) {
      busy.set_value();
      release.get_future().wait();
      return ExportResult{false, false, "denied"};
    };
    SpanCollector collector(bridge, opts);
    EffectMeta root;
    root.label = "parent";
    root.children.push_back({"child"});
    bridge.emit(root);
    busy.get_future().wait();
    auto spans = collector.spans();
    CHECK_EQ(spans.size(), 2u);
    CHECK_EQ(spans.at(0).trace_id.size(), 32u);
    CHECK_EQ(spans.at(0).span_id.size(), 16u);
    CHECK_EQ(spans.at(1).parent_span_id, spans.at(0).span_id);
    CHECK_EQ(spans.at(1).trace_id, spans.at(0).trace_id);
    bridge.emit({"extra"});
    release.set_value();
    collector.flush();
    CHECK_EQ(failures, std::vector<std::string>({"TELEMETRY_SPAN_EXPORT_QUEUE_FULL", "denied"}));
    collector.dispose();
    bridge.emit({"ignored"});
    CHECK_EQ(collector.spans().back().name, "extra");
    std::vector<Value> sent;
    TelemetryPipelineOptions config;
    config.max_queue_size = config.max_batch_size = 4;
    config.exporter = [&](const auto& items) {
      sent.insert(sent.end(), items.begin(), items.end());
      return ExportResult{};
    };
    opts.pipeline = std::make_shared<TelemetryPipeline>(config);
    SpanCollector routed(bridge, opts);
    bridge.emit(root);
    routed.flush();
    CHECK_EQ(sent.size(), 2u);
    CHECK_EQ(*sent.at(1).find("parentSpanId"), *sent.at(0).find("spanId"));
  }

  {
    detail::LocalSocket server;
    auto addr = detail::loopback(0);
    detail::SocketLength len = sizeof(addr);
    CHECK(::bind(server.fd, reinterpret_cast<sockaddr*>(&addr), len) == 0);
    CHECK(::getsockname(server.fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    CHECK(::listen(server.fd, 4) == 0);
    auto receive = [&](int status) {
      return std::async(std::launch::async, [&, status] {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(server.fd, &ready);
        timeval deadline{5, 0};
        std::string request;
        if (select(static_cast<int>(server.fd + 1), &ready, nullptr, nullptr, &deadline) <= 0) return request;
        auto peer = accept(server.fd, nullptr, nullptr);
        char buf[2048];
        while (true) {
          auto n = recv(peer, buf, sizeof(buf), 0);
          if (n <= 0) break;
          request.append(buf, n);
          auto end = request.find("\r\n\r\n");
          auto length = request.find("Content-Length: ");
          if (end != request.npos && length != request.npos &&
              request.size() >= end + 4 + std::stoul(request.substr(length + 16))) break;
        }
        auto response = "HTTP/1.1 " + std::to_string(status) + " Test\r\nRetry-After: 0.25\r\nContent-Length: 0\r\n\r\n";
        send(peer, response.data(), static_cast<int>(response.size()), 0);
        detail::close_socket(peer);
        return request;
      });
    };
    OtlpWireOptions wire;
    wire.endpoint = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/v1/logs";
    wire.service_name = "demo";
    auto pending = receive(503);
    auto fallback = std::make_shared<zeta::runtime::MemorySink>();
    auto sink = resolve_otlp_sink(wire, fallback);
    Observability logs;
    logs.set_sink(sink.sink);
    logs.for_fiber("f", "r").warn("cat", "hello");
    auto request = pending.get();
    CHECK(request.starts_with("POST /v1/logs HTTP/1.1"));
    CHECK(request.find("\"severityNumber\":13") != request.npos);
    CHECK(request.find("fiber.uid") != request.npos);
    sink.flush();
    CHECK_EQ(fallback->size(), 1u);
    auto dir = zftest_util::fresh_dir("zf-wire-fallback");
    auto path = dir / "failed.jsonl";
    auto file = std::make_shared<FileSink>(path);
    auto failed_request = receive(503);
    auto async_sink = resolve_otlp_sink(wire, file);
    logs.set_sink(async_sink.sink);
    auto fields = Value::object({{"k", Value::string("context")}});
    logs.for_fiber("fiber", "run").warn("wire", "failed", fields);
    async_sink.flush();
    CHECK(failed_request.get().starts_with("POST /v1/logs"));
    std::promise<void> entered, resume;
    auto throwing = resolve_async_log_sink([&](const auto&) -> ExportResult {
      entered.set_value();
      resume.get_future().wait();
      throw std::runtime_error("offline");
    }, file);
    logs.set_sink(throwing.sink);
    logs.for_fiber("fiber", "run").warn("wire", "thrown", fields);
    entered.get_future().wait();
    CHECK(std::filesystem::file_size(path) > 0);
    resume.set_value();
    throwing.flush();
    throwing.flush();
    std::ifstream stream(path);
    std::string line;
    fields.set("$fiberUid", Value::string("fiber"));
    fields.set("$runId", Value::string("run"));
    for (auto message : {"failed", "thrown"}) {
      CHECK(static_cast<bool>(std::getline(stream, line)));
      auto json = zeta::runtime::parse_json(line);
      CHECK(json.ok());
      if (json.ok()) {
        CHECK_EQ(*json.value, Value::object({{"level", Value::string("warn")},
            {"category", Value::string("wire")}, {"message", Value::string(message)}, {"fields", fields}}));
      }
    }
    CHECK(!std::getline(stream, line));
    stream.close();
    auto from_spec = resolve_log_sink("otlp:" + wire.endpoint, path.string());
    CHECK_EQ(from_spec.kind, "otlp");
    std::filesystem::remove_all(dir);
    wire.endpoint.replace(wire.endpoint.size() - 4, 4, "traces");
    auto traces = receive(429);
    auto result = export_otlp_spans(wire, {{"trace", "child", "parent", "work", "1", "2", {}}});
    CHECK(!result.ok && result.retryable && result.status == 429 && result.retry_after_ms == 250);
    CHECK(traces.get().find("\"parentSpanId\":\"parent\"") != request.npos);
    auto ok = receive(200);
    CHECK(export_otlp_log(wire, {}).ok);
    CHECK(ok.get().find("resourceLogs") != request.npos);
    auto live = receive(200);
    auto bridge = std::make_shared<EffectBridge>();
    auto restore = set_active_effect_bridge(bridge);
    TelemetryPipelineOptions config;
    config.max_batch_size = config.max_queue_size = 2;
    config.max_attempts = 1;
    config.exporter = [&](const auto& batch) { return export_otlp_span_batch(wire, batch); };
    SpanCollectorOptions settings;
    settings.pipeline = std::make_shared<TelemetryPipeline>(config);
    SpanCollector collector(*bridge, settings);
    zeta::runtime::EffectHost host("live");
    host.effect([](auto&) { return zeta::runtime::Effect::noop(); }, "runtime-to-wire");
    restore();
    collector.flush();
    auto captured = live.get();
    CHECK(captured.starts_with("POST /v1/traces"));
    CHECK(captured.find("runtime-to-wire") != captured.npos);
    CHECK(captured.find("effect.label") != captured.npos);
    auto permanent = receive(400);
    auto rejected = export_otlp_log(wire, {});
    CHECK(!rejected.ok && !rejected.retryable && rejected.status == 400);
    CHECK(!permanent.get().empty());
    wire.allow = [](const auto&) { return false; };
    CHECK(export_otlp_log(wire, {}).error.find("EGRESS_DENIED") != std::string::npos);
    wire.allow = {};
    wire.timeout_ms = 50;
    auto timeout = export_otlp_log(wire, {});
    CHECK(!timeout.ok && timeout.retryable && timeout.error.find("TIMEOUT") != std::string::npos);
    wire.endpoint = "http://example.invalid/v1/logs";
    CHECK(!export_otlp_log(wire, {}).ok);
  }

  {
    auto bridge = std::make_shared<EffectBridge>();
    bridge->run_id = "runtime-run";
    SpanCollector collector(*bridge);
    auto previous = zeta::runtime::active_effect_observer();
    auto restore = set_active_effect_bridge(bridge);
    zeta::runtime::EffectHost host("runtime-fiber");
    host.effect([](auto& child) {
      child.effect([](auto&) { return zeta::runtime::Effect::noop(); }, "nested");
      return zeta::runtime::Effect::noop();
    }, "outer");
    restore();
    CHECK_EQ(zeta::runtime::active_effect_observer(), previous);
    auto spans = collector.spans();
    CHECK_EQ(spans.size(), 2u);
    if (spans.size() == 2) {
      CHECK_EQ(spans[0].name, "outer");
      CHECK_EQ(spans[1].name, "nested");
      CHECK_EQ(spans[1].parent_span_id, spans[0].span_id);
    }
  }

  {
    int calls = 0;
    TelemetryPipelineOptions options;
    options.max_queue_size = options.max_batch_size = 1;
    options.exporter = [&](const std::vector<Value>& items) { calls += static_cast<int>(items.size()); };
    TelemetryPipeline pipeline(options);
    CHECK(pipeline.enqueue(Value::string("sync")));
    pipeline.shutdown();
    CHECK_EQ(calls, 1);
  }

  return zftest::finish();
}