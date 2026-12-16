#include "zeta/framework/observability.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <utility>

#include "zeta/runtime/json.hpp"

namespace zeta::framework {
namespace {

std::string redact_with(const std::string& text,
                        const Observability::CompiledRule* rules,
                        std::size_t count) {
  std::string out = text;
  for (std::size_t i = 0; i < count; ++i) {
    const auto& rule = rules[i];
    if (rule.match.empty()) continue;
    if (rule.regex) {
      out = std::regex_replace(out, rule.pattern, rule.replace);
    } else {
      std::string rebuilt;
      std::size_t pos = 0;
      while (true) {
        const std::size_t hit = out.find(rule.match, pos);
        if (hit == std::string::npos) {
          rebuilt.append(out, pos, std::string::npos);
          break;
        }
        rebuilt.append(out, pos, hit - pos);
        rebuilt += rule.replace;
        pos = hit + rule.match.size();
      }
      out = std::move(rebuilt);
    }
  }
  return out;
}

Value redact_value_with(const Value& value,
                        const Observability::CompiledRule* rules,
                        std::size_t count) {
  if (const std::string* text = value.as_string()) {
    return Value::string(redact_with(*text, rules, count));
  }
  if (const auto* array = value.as_array()) {
    Value::Array out;
    out.reserve(array->size());
    for (const auto& item : *array) out.push_back(redact_value_with(item, rules, count));
    return Value::array(std::move(out));
  }
  if (const auto* object = value.as_object()) {
    Value result = Value::object({});
    for (const auto& kv : *object) {
      result.set(kv.first, redact_value_with(kv.second, rules, count));
    }
    return result;
  }
  return value;
}

}  // namespace

FileSink::FileSink(std::filesystem::path path) : path_(std::move(path)) {
  std::error_code ec;
  if (path_.has_parent_path()) {
    std::filesystem::create_directories(path_.parent_path(), ec);
  }
  std::ofstream probe(path_, std::ios::app);
  if (!probe) {
    throw std::runtime_error("cannot open log file: " + path_.generic_string());
  }
}

void FileSink::emit(const runtime::LogRecord& record) {
  Value line = Value::object({
      {"level", Value::string(runtime::log_level_name(record.level))},
      {"category", Value::string(record.category)},
      {"message", Value::string(record.message)},
      {"fields", record.fields},
  });
  auto text = runtime::serialize_json(line);
  if (!text.ok()) return;
  const std::lock_guard<std::mutex> lock(mu_);
  std::ofstream out(path_, std::ios::app);
  if (out) {
    out << *text.text << "\n";
  }
}

ResolveSinkResult resolve_log_sink(const std::string& spec,
                                   const std::string& fallback_file_path) {
  if (spec.empty() || spec == "memory") {
    return ResolveSinkResult{std::make_shared<runtime::MemorySink>(), "memory", ""};
  }
  if (spec == "stderr") {
    return ResolveSinkResult{std::make_shared<runtime::StderrSink>(), "stderr", ""};
  }
  const std::string file_prefix = "file:";
  if (spec.rfind(file_prefix, 0) == 0) {
    const std::string path = spec.substr(file_prefix.size());
    if (path.empty()) {
      throw std::invalid_argument("file sink spec needs a path: " + spec);
    }
    return ResolveSinkResult{std::make_shared<FileSink>(path), "file", path};
  }
  const std::string otlp_prefix = "otlp:";
  if (spec.rfind(otlp_prefix, 0) == 0) {
    if (fallback_file_path.empty()) {
      throw std::invalid_argument(
          "otlp sink spec needs a fallback file path: " + spec);
    }
    OtlpWireOptions options;
    options.endpoint = spec.substr(otlp_prefix.size());
    auto sink = resolve_otlp_sink(options, std::make_shared<FileSink>(fallback_file_path));
    if (sink.mode == "otlp") return {sink.sink, "otlp", {}};
    return {sink.sink, "file-fallback", "unsupported endpoint fell back to file sink"};
  }
  throw std::invalid_argument("unknown log sink spec: " + spec);
}

LogSinkResolution resolve_log_sink(const LogSinkOptions& options) {
  const bool has_scheme = options.endpoint.rfind("http://", 0) == 0 ||
                         options.endpoint.rfind("https://", 0) == 0;
  std::string host = options.endpoint;
  const std::size_t scheme_end = host.find("://");
  if (scheme_end != std::string::npos) host = host.substr(scheme_end + 3);
  const bool reachable = has_scheme && !host.empty() && host != "/";
  if (!reachable) {
    return LogSinkResolution{"file", options.file};
  }
  class FallbackSink : public runtime::LogSink {
   public:
    FallbackSink(std::shared_ptr<runtime::LogSink> exporter,
                 std::shared_ptr<runtime::LogSink> file)
        : exporter_(std::move(exporter)), file_(std::move(file)) {}
    void emit(const runtime::LogRecord& record) override {
      try {
        if (exporter_) {
          exporter_->emit(record);
          return;
        }
      } catch (...) {
      }
      try {
        if (file_) file_->emit(record);
      } catch (...) {
      }
    }

   private:
    std::shared_ptr<runtime::LogSink> exporter_;
    std::shared_ptr<runtime::LogSink> file_;
  };
  return LogSinkResolution{
      "otlp", std::make_shared<FallbackSink>(options.exporter, options.file)};
}

Observability::Observability()
    : sink_(std::make_shared<runtime::MemorySink>()) {
  logger_.set_sink(sink_);
  logger_.set_minimum_level(runtime::LogLevel::Debug);
}

std::string Observability::redact_text(std::string text) const {
  const std::lock_guard<std::mutex> lock(mu_);
  if (rules_.empty()) return text;
  return redact_with(text, rules_.data(), rules_.size());
}

Value Observability::redact_value(const Value& value) const {
  const std::lock_guard<std::mutex> lock(mu_);
  if (rules_.empty()) return value;
  return redact_value_with(value, rules_.data(), rules_.size());
}

void Observability::emit_message(LogMessage message) {
  message.message = redact_text(std::move(message.message));
  message.fields = redact_value(message.fields);
  Value fields;
  if (message.fields.is_object()) {
    fields = message.fields;
    if (!message.fiber_uid.empty()) {
      fields.set("$fiberUid", Value::string(message.fiber_uid));
    }
    if (!message.run_id.empty()) {
      fields.set("$runId", Value::string(message.run_id));
    }
  } else {
    Value::Object wrapped;
    wrapped.emplace_back("$value", message.fields);
    if (!message.fiber_uid.empty()) {
      wrapped.emplace_back("$fiberUid", Value::string(message.fiber_uid));
    }
    if (!message.run_id.empty()) {
      wrapped.emplace_back("$runId", Value::string(message.run_id));
    }
    fields = Value::object(std::move(wrapped));
  }
  logger_.emit(message.level, std::move(message.category),
               std::move(message.message), std::move(fields));
}

void Observability::emit(runtime::LogLevel level, std::string category,
                         std::string message, Value fields) {
  LogMessage record;
  record.level = level;
  record.category = std::move(category);
  record.message = std::move(message);
  record.fields = std::move(fields);
  emit_message(std::move(record));
}

void Observability::trace(std::string category, std::string message,
                          Value fields) {
  emit(runtime::LogLevel::Trace, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::debug(std::string category, std::string message,
                          Value fields) {
  emit(runtime::LogLevel::Debug, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::info(std::string category, std::string message,
                         Value fields) {
  emit(runtime::LogLevel::Info, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::warn(std::string category, std::string message,
                         Value fields) {
  emit(runtime::LogLevel::Warn, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::error(std::string category, std::string message,
                          Value fields) {
  emit(runtime::LogLevel::Error, std::move(category), std::move(message),
       std::move(fields));
}

Observability::ForFiberLogger Observability::for_fiber(std::string fiber_uid,
                                                       std::string run_id) {
  ForFiberLogger scoped;
  scoped.owner = this;
  scoped.fiber_uid = std::move(fiber_uid);
  scoped.run_id = std::move(run_id);
  return scoped;
}

void Observability::ForFiberLogger::emit(runtime::LogLevel level,
                                         std::string category,
                                         std::string message, Value fields) {
  if (owner == nullptr) return;
  LogMessage record;
  record.fiber_uid = fiber_uid;
  record.run_id = run_id;
  record.level = level;
  record.category = std::move(category);
  record.message = std::move(message);
  record.fields = std::move(fields);
  owner->emit_message(std::move(record));
}

void Observability::ForFiberLogger::trace(std::string category,
                                          std::string message, Value fields) {
  emit(runtime::LogLevel::Trace, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::ForFiberLogger::debug(std::string category,
                                          std::string message, Value fields) {
  emit(runtime::LogLevel::Debug, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::ForFiberLogger::info(std::string category,
                                         std::string message, Value fields) {
  emit(runtime::LogLevel::Info, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::ForFiberLogger::warn(std::string category,
                                         std::string message, Value fields) {
  emit(runtime::LogLevel::Warn, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::ForFiberLogger::error(std::string category,
                                          std::string message, Value fields) {
  emit(runtime::LogLevel::Error, std::move(category), std::move(message),
       std::move(fields));
}

bool Observability::set_redact_rules(std::vector<RedactRule> rules) {
  std::vector<CompiledRule> compiled;
  compiled.reserve(rules.size());
  for (auto& rule : rules) {
    CompiledRule entry;
    entry.match = rule.match;
    entry.replace = rule.replace;
    entry.regex = rule.regex;
    entry.case_insensitive = rule.case_insensitive;
    if (rule.regex) {
      try {
        entry.pattern = std::regex(
            rule.match, rule.case_insensitive
                           ? std::regex_constants::ECMAScript | std::regex_constants::icase
                           : std::regex_constants::ECMAScript);
      } catch (const std::regex_error&) {
        // Report failure by return value: throwing an STL logic_error
        // (and reading regex_error::what()) is unsafe under ASan with
        // the MSVC STL (observed access violations). Rules compiled
        // so far are discarded; the installed set is unchanged.
        return false;
      }
    }
    compiled.push_back(std::move(entry));
  }
  const std::lock_guard<std::mutex> lock(mu_);
  rules_ = std::move(compiled);
  return true;
}

std::vector<RedactRule> Observability::redact_rules() const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<RedactRule> out;
  out.reserve(rules_.size());
  for (const auto& rule : rules_) {
    out.push_back(RedactRule{rule.match, rule.replace, rule.regex,
                             rule.case_insensitive});
  }
  return out;
}

std::size_t Observability::redact_rule_count() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return rules_.size();
}

std::uint64_t Observability::subscribe(std::string event,
                                       EventHandler handler) {
  const std::uint64_t bus_token = bus_.on(
      event,
      [event, handler = std::move(handler)](
          const Value& payload, const EventBus::NextFn&) mutable
          -> std::optional<Value> {
        if (handler) handler(event, payload);
        return std::nullopt;
      });
  const std::lock_guard<std::mutex> lock(mu_);
  const std::uint64_t token = next_token_++;
  facade_to_bus_[token] = bus_token;
  return token;
}

bool Observability::unsubscribe(std::uint64_t token) {
  std::optional<std::uint64_t> bus_token;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    auto it = facade_to_bus_.find(token);
    if (it == facade_to_bus_.end()) return false;
    bus_token = it->second;
    facade_to_bus_.erase(it);
  }
  return bus_.off(*bus_token);
}

EmitResult Observability::emit_event(const std::string& event,
                                     const Value& payload) {
  return bus_.emit(event, payload);
}

EmitResult Observability::emit_event_mode(EmitMode mode,
                                          const std::string& event,
                                          const Value& payload) {
  return bus_.emit_mode(mode, event, payload);
}

void Observability::set_sink(std::shared_ptr<runtime::LogSink> sink) {
  logger_.set_sink(sink);
  sink_ = std::dynamic_pointer_cast<runtime::MemorySink>(sink);
}

void Observability::set_minimum_level(runtime::LogLevel level) {
  logger_.set_minimum_level(level);
}

runtime::LogLevel Observability::minimum_level() const {
  return logger_.minimum_level();
}

std::vector<LogMessage> Observability::log_messages() const {
  std::vector<LogMessage> out;
  for (const auto& record : records()) {
    LogMessage message;
    message.level = record.level;
    message.category = record.category;
    message.message = record.message;
    message.fields = record.fields;
    if (const auto* object = record.fields.as_object()) {
      Value fields = Value::object({});
      for (const auto& kv : *object) {
        if (kv.first == "$fiberUid" && kv.second.is_string()) {
          message.fiber_uid = *kv.second.as_string();
        } else if (kv.first == "$runId" && kv.second.is_string()) {
          message.run_id = *kv.second.as_string();
        } else if (kv.first == "$value") {
          message.fields = kv.second;
        } else {
          fields.set(kv.first, kv.second);
        }
      }
      if (message.fields.is_object()) message.fields = std::move(fields);
    }
    out.push_back(std::move(message));
  }
  return out;
}

const std::vector<RedactRule>& default_redact_rules() {
  static const std::vector<RedactRule> rules = {
      RedactRule{
          R"(\b(api[_-]?key|token|password|authorization|cookie|credential)\b\s*[:=]\s*("[^"]*"|'[^']*'|\S+))",
          "$1=<redacted>", true, true},
      RedactRule{R"(Bearer\s+[A-Za-z0-9._~+/-]+=*)", "Bearer <redacted>",
                 true, true},
      RedactRule{R"(\bsk-[A-Za-z0-9_-]{16,})", "[REDACTED]", true, false},
  };
  return rules;
}

namespace {

std::string apply_redact_rules(const std::string& text,
                              const std::vector<RedactRule>& rules) {
  std::string out = text;
  for (const auto& rule : rules) {
    if (rule.match.empty()) continue;
    if (rule.regex) {
      try {
        const auto flags = rule.case_insensitive
                               ? std::regex_constants::ECMAScript | std::regex_constants::icase
                               : std::regex_constants::ECMAScript;
        out = std::regex_replace(out, std::regex(rule.match, flags),
                                 rule.replace);
      } catch (const std::regex_error&) {
        continue;
      }
    } else {
      std::string rebuilt;
      std::size_t pos = 0;
      while (true) {
        const std::size_t hit = out.find(rule.match, pos);
        if (hit == std::string::npos) {
          rebuilt.append(out, pos, std::string::npos);
          break;
        }
        rebuilt.append(out, pos, hit - pos);
        rebuilt += rule.replace;
        pos = hit + rule.match.size();
      }
      out = std::move(rebuilt);
    }
  }
  return out;
}

}  // namespace

std::string redact_sensitive(const std::string& value,
                             const std::vector<RedactRule>& extra) {
  std::vector<RedactRule> rules = default_redact_rules();
  rules.insert(rules.end(), extra.begin(), extra.end());
  return apply_redact_rules(value, rules);
}

std::string format_log_line(const LogMessage& message,
                            long long timestamp_ms) {
  if (timestamp_ms < 0) {
    timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  }
  std::string line = std::to_string(timestamp_ms);
  line += " ";
  line += runtime::log_level_name(message.level);
  if (!message.run_id.empty()) {
    line += " ";
    line += message.run_id;
  }
  line += " fiber=";
  line += message.fiber_uid;
  if (!message.category.empty()) {
    line += " category=";
    line += message.category;
  }
  const auto* fields = message.fields.as_object();
  if (fields != nullptr && !fields->empty()) {
    auto serialized = runtime::serialize_json(message.fields);
    if (serialized.ok()) {
      line += " fields=";
      line += *serialized.text;
    }
  }
  line += " ";
  line += message.message;
  return line;
}

std::function<std::string()> lazy_run_id(
    std::function<std::string()> create_id) {
  if (!create_id) {
    create_id = [] {
      static std::atomic<std::uint64_t> counter{1};
      return "run-" + std::to_string(counter.fetch_add(1));
    };
  }
  auto cached = std::make_shared<std::string>();
  return [cached, create_id]() {
    if (cached->empty()) *cached = create_id();
    return *cached;
  };
}

namespace {

void collect_spans(const EffectMeta& meta, const std::string& span_id,
                   const std::optional<std::string>& parent_id,
                   std::vector<Span>& out) {
  out.push_back(Span{span_id, parent_id, meta.label});
  for (std::size_t index = 0; index < meta.children.size(); ++index) {
    collect_spans(meta.children[index], span_id + "." + std::to_string(index),
                  span_id, out);
  }
}

}  // namespace

std::vector<Span> spans_from_effect_meta(const EffectMeta& meta) {
  std::vector<Span> spans;
  collect_spans(meta, "0", std::nullopt, spans);
  return spans;
}

std::function<void()> EffectBridge::on_effect(Handler handler) {
  std::uint64_t id = 0;
  {
    const std::lock_guard<std::mutex> lock(state_->mu);
    id = state_->next++;
    state_->handlers.emplace(id, std::move(handler));
  }
  auto state = state_;
  return [state, id] {
    const std::lock_guard<std::mutex> lock(state->mu);
    state->handlers.erase(id);
  };
}

void EffectBridge::emit(const EffectMeta& meta) {
  std::vector<Handler> handlers;
  {
    const std::lock_guard<std::mutex> lock(state_->mu);
    for (const auto& entry : state_->handlers) handlers.push_back(entry.second);
  }
  for (auto& handler : handlers) {
    try {
      handler(meta);
    } catch (...) {
    }
  }
}

namespace {

std::mutex& bridge_mutex() {
  static std::mutex mu;
  return mu;
}

EffectMeta to_framework_meta(const runtime::EffectMeta& source) {
  EffectMeta meta;
  meta.label = source.label;
  if (source.run_id) meta.fields.set("runId", Value::string(*source.run_id));
  if (source.fiber_uid) meta.fields.set("fiberUid", Value::string(*source.fiber_uid));
  for (const auto& child : source.children) {
    if (child) meta.children.push_back(to_framework_meta(*child));
  }
  return meta;
}

// Runtime observers are borrowed. A stable adapter keeps concurrent
// effect emission safe when an installation is replaced or restored.
class ActiveBridgeObserver final : public runtime::EffectObserver {
 public:
  std::optional<std::string> run_id() const override {
    auto bridge = active_effect_bridge();
    return bridge ? bridge->run_id : std::nullopt;
  }
  void emit(std::shared_ptr<runtime::EffectMeta> meta) override {
    auto bridge = active_effect_bridge();
    if (bridge && meta) bridge->emit(to_framework_meta(*meta));
  }
};

std::shared_ptr<EffectBridge>& bridge_slot() {
  static std::shared_ptr<EffectBridge> bridge;
  return bridge;
}

}  // namespace

std::function<void()> set_active_effect_bridge(
    std::shared_ptr<EffectBridge> bridge) {
  static ActiveBridgeObserver adapter;
  std::lock_guard lock(bridge_mutex());
  auto previous = std::exchange(bridge_slot(), std::move(bridge));
  auto restore = runtime::set_active_effect_observer(bridge_slot() ? &adapter : nullptr);
  auto armed = std::make_shared<std::atomic<bool>>(true);
  return [previous, restore, armed] {
    std::lock_guard lock(bridge_mutex());
    if (!armed->exchange(false)) return;
    restore();
    bridge_slot() = previous;
  };
}

std::shared_ptr<EffectBridge> active_effect_bridge() {
  const std::lock_guard<std::mutex> lock(bridge_mutex());
  return bridge_slot();
}

RedactorPlugin::RedactorPlugin(std::vector<RedactRule> extra) {
  rules_ = default_redact_rules();
  rules_.insert(rules_.end(), extra.begin(), extra.end());
}

std::string RedactorPlugin::redact(const std::string& value) const {
  return apply_redact_rules(value, rules_);
}

Context::Disposer RedactorPlugin::install(Observability& observability) {
  auto previous = observability.redact_rules();
  observability.set_redact_rules(rules_);
  return Context::Disposer(
      [&observability, previous]() { observability.set_redact_rules(previous); });
}

void RedactorPlugin::assert_no_credential_in_labels(
    const std::map<std::string, std::string>& labels) const {
  const std::regex sensitive(
      R"(\b(api[_-]?key|token|password|authorization|cookie|credential|secret)\b)",
      std::regex_constants::ECMAScript | std::regex_constants::icase);
  const std::regex sk_value(R"(^sk-[A-Za-z0-9_-]{16,})");
  for (const auto& entry : labels) {
    if (std::regex_search(entry.first, sensitive) ||
        std::regex_search(entry.second, sk_value) ||
        entry.second.rfind("Bearer ", 0) == 0) {
      throw std::runtime_error("CREDENTIAL_IN_LABEL: " + entry.first);
    }
  }
}

TelemetryAttributes resource_attributes(const ResourceOptions& options) {
  TelemetryAttributes attrs{{"service.name", options.service_name}};
  if (options.environment) attrs["deployment.environment.name"] = *options.environment;
  if (options.client) attrs["opencode.client"] = *options.client;
  if (options.run_id) attrs["opencode.run"] = *options.run_id;
  if (options.instance_id) attrs["service.instance.id"] = *options.instance_id;
  return attrs;
}

OtlpSpan with_span_dimensions(OtlpSpan span, const SpanDimensions& dims) {
  if (!dims.plugin_id.empty()) span.attributes["plugin.id"] = dims.plugin_id;
  if (!dims.fiber_uid.empty()) span.attributes["fiber.uid"] = dims.fiber_uid;
  if (!dims.tool_name.empty()) span.attributes["gen_ai.tool.name"] = dims.tool_name;
  if (!dims.tenant_realm.empty()) span.attributes["tenant.realm"] = dims.tenant_realm;
  return span;
}

std::vector<OtlpSpan> filter_spans_by_dimension(const std::vector<OtlpSpan>& spans,
                                               std::string_view dimension, std::string_view value) {
  static const TelemetryAttributes keys{{"pluginId", "plugin.id"}, {"fiberUid", "fiber.uid"},
                                        {"toolName", "gen_ai.tool.name"}, {"tenantRealm", "tenant.realm"}};
  auto key = keys.find(std::string(dimension));
  std::vector<OtlpSpan> out;
  if (key != keys.end()) for (const auto& span : spans) {
    auto it = span.attributes.find(key->second);
    if (it != span.attributes.end() && it->second == value) out.push_back(span);
  }
  return out;
}

namespace {
thread_local std::map<const int*, SpanContext> active_contexts;
}

SpanContextManager::SpanContextManager(std::function<bool()> loader) {
  try {
    if (loader && !loader()) diagnostic_ = "SDK unavailable";
  } catch (const std::exception& ex) {
    diagnostic_ = std::string("SDK unavailable: ") + ex.what();
  } catch (...) {
    diagnostic_ = "SDK unavailable";
  }
}

std::optional<SpanContext> SpanContextManager::active() const {
  auto it = active_contexts.find(identity_.get());
  if (it == active_contexts.end()) return std::nullopt;
  return it->second;
}

SpanContextManager::Scope::Scope(const SpanContextManager& owner, std::optional<SpanContext> context)
    : manager(owner), previous(owner.active()) {
  if (context && owner.diagnostic_.empty()) active_contexts[owner.identity_.get()] = std::move(*context);
  else active_contexts.erase(owner.identity_.get());
}

SpanContextManager::Scope::~Scope() {
  if (previous) active_contexts[manager.identity_.get()] = std::move(*previous);
  else active_contexts.erase(manager.identity_.get());
}

}  // namespace zeta::framework
