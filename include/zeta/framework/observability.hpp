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
#include <string>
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
// "otlp:<url>" -> file fallback at fallback_file_path (C++ has no
// OTLP exporter; the fallback is the observable resolution result).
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

}  // namespace zeta::framework