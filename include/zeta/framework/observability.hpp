#pragma once

// Observability facade (IF-05): the only logging/event path framework
// code uses.
//
// Logging: structured LogMessage records (fiber/run identity, level,
// category, message, fields) flow through redaction rules and into
// the single current sink. The sink is the single source of truth:
// set_sink replaces both the logger target and the in-memory view.
// The default minimum level is Debug (Trace exists only when an
// embedder explicitly lowers the threshold).
//
// Events: subscribe/emit_event delegate to the EventBus with default
// serial dispatch and per-listener exception isolation. Emitting an
// event never writes a log record.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "zeta/framework/context.hpp"
#include "zeta/framework/events.hpp"
#include "zeta/framework/objects.hpp"
#include "zeta/runtime/log.hpp"

namespace zeta::framework {

class Observability;

struct LogMessage {
  std::string fiber_uid;
  std::string run_id;
  runtime::LogLevel level = runtime::LogLevel::Info;
  std::string category;
  std::string message;
  Value fields = Value::object({});
};

struct RedactRule {
  std::string match;
  std::string replace;
  bool regex = false;
  bool case_insensitive = false;
};

// Default credential patterns (api keys, bearer tokens, sk- keys).
const std::vector<RedactRule>& default_redact_rules();

// Applies the default rules plus extras to one string.
std::string redact_sensitive(const std::string& value,
                             const std::vector<RedactRule>& extra = {});

// Single-line structured rendering: timestamp, level, run, fiber,
// category, optional name, then the message.
std::string format_log_line(const LogMessage& message,
                            long long timestamp_ms = -1);

// Caches the first id produced by create_id (default: process-local
// counter-based id) so one run shares a stable run id.
std::function<std::string()> lazy_run_id(
    std::function<std::string()> create_id = {});

// Effect metadata tree captured by the runtime effect observer.
struct EffectMeta {
  std::string label;
  Value fields = Value::object({});
  std::vector<EffectMeta> children;
};

struct Span {
  std::string span_id;
  std::optional<std::string> parent_id;
  std::string name;
};

// Flattens an effect tree into spans with path ids ("0", "0.1", ...).
std::vector<Span> spans_from_effect_meta(const EffectMeta& meta);

// Fan-out for effect metadata with per-handler exception isolation.
class EffectBridge {
 public:
  using Handler = std::function<void(const EffectMeta&)>;
  std::optional<std::string> run_id;
  std::function<void()> on_effect(Handler handler);
  void emit(const EffectMeta& meta);

 private:
  struct State {
    std::mutex mu;
    std::map<std::uint64_t, Handler> handlers;
    std::uint64_t next = 1;
  };
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

// Installs (or clears, with nullptr) the active bridge; the returned
// callable restores the previous bridge once.
std::function<void()> set_active_effect_bridge(
    std::shared_ptr<EffectBridge> bridge);
std::shared_ptr<EffectBridge> active_effect_bridge();

// Applies redaction rules to the observability facade and to event
// payload strings while installed.
class RedactorPlugin {
 public:
  explicit RedactorPlugin(std::vector<RedactRule> extra = {});
  const std::vector<RedactRule>& rules() const { return rules_; }
  std::string redact(const std::string& value) const;
  Context::Disposer install(Observability& observability);
  void assert_no_credential_in_labels(
      const std::map<std::string, std::string>& labels) const;

 private:
  std::vector<RedactRule> rules_;
};

// Appends one JSON object per line to a file.
class FileSink : public runtime::LogSink {
 public:
  explicit FileSink(std::filesystem::path path);
  void emit(const runtime::LogRecord& record) override;
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
  mutable std::mutex mu_;
};

struct ResolveSinkResult {
  std::shared_ptr<runtime::LogSink> sink;
  std::string kind;
  std::string detail;
};

// Resolves a sink spec: "" or "memory" -> in-memory recorder,
// "stderr" -> stderr sink, "file:<path>" -> file sink,
// "otlp:<url>" -> async loopback exporter with file fallback.
// Unknown specs throw std::invalid_argument.
ResolveSinkResult resolve_log_sink(const std::string& spec,
                                   const std::string& fallback_file_path = "");

// TS-shaped resolution: an endpoint plus an exporter and a file sink.
// An unreachable endpoint resolves to the file sink; a reachable one
// resolves to an OTLP sink that falls back to the file sink when the
// exporter throws (synchronous C++ stand-in for a failed export).
struct LogSinkOptions {
  std::string endpoint;
  std::shared_ptr<runtime::LogSink> exporter;
  std::shared_ptr<runtime::LogSink> file;
};

struct LogSinkResolution {
  std::string mode;  // "otlp" or "file"
  std::shared_ptr<runtime::LogSink> sink;
  std::function<void()> flush = [] {};
};

// Endpoint reachability is a conservative URL-shape check (http/https
// scheme with a non-empty host), since C++ has no WHATWG URL parser.
LogSinkResolution resolve_log_sink(const LogSinkOptions& options);

class Observability {
 public:
  using EventHandler =
      std::function<void(const std::string& event, const Value& payload)>;

  // Fiber-scoped logging helper returned by for_fiber().
  struct ForFiberLogger {
    Observability* owner = nullptr;
    std::string fiber_uid;
    std::string run_id;
    void emit(runtime::LogLevel level, std::string category,
              std::string message, Value fields = Value::object({}));
    void trace(std::string category, std::string message,
               Value fields = Value::object({}));
    void debug(std::string category, std::string message,
               Value fields = Value::object({}));
    void info(std::string category, std::string message,
              Value fields = Value::object({}));
    void warn(std::string category, std::string message,
              Value fields = Value::object({}));
    void error(std::string category, std::string message,
               Value fields = Value::object({}));
  };

  Observability();

  void emit_message(LogMessage message);
  void emit(runtime::LogLevel level, std::string category,
            std::string message, Value fields = Value::object({}));
  void trace(std::string category, std::string message,
             Value fields = Value::object({}));
  void debug(std::string category, std::string message,
             Value fields = Value::object({}));
  void info(std::string category, std::string message,
            Value fields = Value::object({}));
  void warn(std::string category, std::string message,
            Value fields = Value::object({}));
  void error(std::string category, std::string message,
             Value fields = Value::object({}));
  ForFiberLogger for_fiber(std::string fiber_uid, std::string run_id);

  // Redaction rules run in order on the message text and on every
  // string value inside fields, before the record reaches the sink.
  // Literal rules replace all non-overlapping occurrences. Regex
  // rules use ECMAScript syntax with capture backreferences in the
  // replacement (for example "$1[redacted]"). Returns false when
  // any regex is invalid; the previous rule set stays installed.
  bool set_redact_rules(std::vector<RedactRule> rules);
  std::vector<RedactRule> redact_rules() const;
  std::size_t redact_rule_count() const;

  std::uint64_t subscribe(std::string event, EventHandler handler);
  bool unsubscribe(std::uint64_t token);
  // Serial fan-out with exception isolation. Writes no log record.
  EmitResult emit_event(const std::string& event, const Value& payload);
  EmitResult emit_event_mode(EmitMode mode, const std::string& event,
                             const Value& payload);
  EventBus& events() { return bus_; }
  const EventBus& events() const { return bus_; }

  void set_sink(std::shared_ptr<runtime::LogSink> sink);
  std::shared_ptr<runtime::MemorySink> memory_sink() const { return sink_; }
  void set_minimum_level(runtime::LogLevel level);
  runtime::LogLevel minimum_level() const;
  std::size_t log_count() const { return sink_ ? sink_->size() : 0; }
  std::vector<runtime::LogRecord> records() const {
    return sink_ ? sink_->records() : std::vector<runtime::LogRecord>{};
  }
  std::vector<LogMessage> log_messages() const;

 public:
  // Implementation detail shared with the redaction helpers.
  struct CompiledRule {
    std::string match;
    std::string replace;
    bool regex = false;
    bool case_insensitive = false;
    std::regex pattern;
  };

 private:
  std::string redact_text(std::string text) const;
  Value redact_value(const Value& value) const;

  runtime::Logger logger_;
  std::shared_ptr<runtime::MemorySink> sink_;
  EventBus bus_;
  std::vector<CompiledRule> rules_;
  mutable std::mutex mu_;
  std::map<std::uint64_t, std::uint64_t> facade_to_bus_;
  std::uint64_t next_token_ = 1;
};

struct SpoolEntry {
  std::string id;
  Value value;
};

int telemetry_spool_lock_port(const std::filesystem::path& path);

class FileTelemetrySpool {
 public:
  explicit FileTelemetrySpool(std::filesystem::path path,
      std::function<std::string()> create_id = {}, int timeout_ms = 5000, int retry_ms = 10);
  ~FileTelemetrySpool();
  std::vector<SpoolEntry> load(std::size_t limit = std::size_t(-1),
                              const std::set<std::string>& exclude = {});
  SpoolEntry enqueue(Value value);
  void ack(const std::string& id);
  void compact();
  void close();

 private:
  void acquire();
  std::filesystem::path path_;
  std::function<std::string()> create_id_;
  int timeout_ms_, retry_ms_;
  std::mutex mu_;
  bool closed_ = false;
  std::optional<std::uintptr_t> socket_;
};

struct ExportResult {
  bool ok = true;
  bool retryable = false;
  std::string error;
  int status = 0;
  double retry_after_ms = 0;
};

struct TelemetryFailure {
  std::string reason;
  ExportResult result;
  SpoolEntry item;
};

// A synchronous exporter may signal success by returning normally.
template <class T> class TelemetryExporter {
 public:
  TelemetryExporter() = default;
  template <class F> requires std::is_invocable_v<F&, const T&> &&
      (!std::is_same_v<std::decay_t<F>, TelemetryExporter>)
  TelemetryExporter(F fn) {
    callback_ = [fn = std::move(fn)](const T& item) mutable -> ExportResult {
      if constexpr (std::is_void_v<std::invoke_result_t<F&, const T&>>) {
        fn(item);
        return {};
      } else {
        return fn(item);
      }
    };
  }
  explicit operator bool() const { return static_cast<bool>(callback_); }
  ExportResult operator()(const T& item) const { return callback_(item); }
 private:
  std::function<ExportResult(const T&)> callback_;
};

struct TelemetryPipelineOptions {
  TelemetryExporter<std::vector<Value>> exporter;
  std::size_t max_queue_size = 0, max_batch_size = 0, max_in_flight = 1;
  std::size_t max_attempts = 4, compact_every_ack = 128;
  double initial_backoff_ms = 100, max_backoff_ms = 5000;
  std::function<void(double)> sleep;
  std::function<double()> random;
  std::shared_ptr<FileTelemetrySpool> spool;
  std::function<void(const TelemetryFailure&)> on_failure;
};

struct TelemetryStats {
  std::size_t queue_size, in_flight_size, max_in_flight;
  bool accepting;
};

class TelemetryPipeline {
 public:
  explicit TelemetryPipeline(TelemetryPipelineOptions options);
  ~TelemetryPipeline();
  void start();
  std::size_t recover();
  bool enqueue(Value value);
  void flush();
  void shutdown();
  TelemetryStats stats() const;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

using TelemetryAttributes = std::map<std::string, std::string>;
struct ResourceOptions {
  std::string service_name;
  std::optional<std::string> environment, client, run_id, instance_id;
};
TelemetryAttributes resource_attributes(const ResourceOptions& options);

struct OtlpSpan {
  std::string trace_id, span_id;
  std::optional<std::string> parent_span_id;
  std::string name, start_time_unix_nano, end_time_unix_nano;
  TelemetryAttributes attributes;
};

struct SpanDimensions {
  std::string plugin_id, fiber_uid, tool_name, tenant_realm;
};
OtlpSpan with_span_dimensions(OtlpSpan span, const SpanDimensions& dims);
std::vector<OtlpSpan> filter_spans_by_dimension(const std::vector<OtlpSpan>& spans,
                                               std::string_view dimension, std::string_view value);

struct SpanContext { std::string trace_id, span_id; };

class SpanContextManager {
 public:
  explicit SpanContextManager(std::function<bool()> loader = {});
  const std::string& diagnostic() const { return diagnostic_; }
  std::optional<SpanContext> active() const;

  template <class F> decltype(auto) run(SpanContext context, F&& fn) const {
    Scope scope(*this, std::move(context));
    return std::invoke(std::forward<F>(fn));
  }

  // Capture before handing work to a different executor thread.
  template <class F> auto bind(F fn) const {
    return [manager = *this, context = active(), fn = std::move(fn)](auto&&... args) mutable -> decltype(auto) {
      Scope scope(manager, context);
      return std::invoke(fn, std::forward<decltype(args)>(args)...);
    };
  }

 private:
  struct Scope {
    const SpanContextManager& manager;
    std::optional<SpanContext> previous;
    Scope(const SpanContextManager& owner, std::optional<SpanContext> context);
    ~Scope();
  };
  std::shared_ptr<int> identity_ = std::make_shared<int>();
  std::string diagnostic_;
};

Value span_value(const OtlpSpan& span);

struct SpanCollectorOptions {
  TelemetryExporter<std::vector<OtlpSpan>> exporter;
  std::shared_ptr<TelemetryPipeline> pipeline;
  std::size_t max_recorded_spans = 10000, max_pending_batches = 64;
  std::function<void(const std::string&)> on_export_failure;
};

class SpanCollector {
 public:
  explicit SpanCollector(EffectBridge& bridge, SpanCollectorOptions options = {});
  ~SpanCollector();
  SpanCollector(const SpanCollector&) = delete;
  SpanCollector& operator=(const SpanCollector&) = delete;
  std::vector<OtlpSpan> spans() const;
  void flush();
  void dispose();

 private:
  struct State;
  std::shared_ptr<State> state_;
  std::function<void()> stop_;
};

struct OtlpWireOptions {
  std::string endpoint;
  std::string service_name = "zeta-agent";
  TelemetryAttributes headers;
  int timeout_ms = 10000;
  std::function<void(const ExportResult&)> on_failure;
  std::function<bool(const std::string&)> allow;
};

// The native HTTP transport only accepts literal loopback or localhost.
ExportResult export_otlp_log(const OtlpWireOptions& options, const LogMessage& message);
ExportResult export_otlp_spans(const OtlpWireOptions& options, const std::vector<OtlpSpan>& spans);
ExportResult export_otlp_span_batch(const OtlpWireOptions& options, const std::vector<Value>& spans);
LogSinkResolution resolve_async_log_sink(
    std::function<ExportResult(const runtime::LogRecord&)> exporter,
    std::shared_ptr<runtime::LogSink> file);
LogSinkResolution resolve_otlp_sink(OtlpWireOptions options, std::shared_ptr<runtime::LogSink> file);

}  // namespace zeta::framework