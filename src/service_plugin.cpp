#include "zeta/framework/service_plugin.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <random>
#include "zeta/runtime/json.hpp"
#include <utility>

namespace zeta::framework {

const ContextKey& log_key() {
  static const ContextKey key = define_key("framework", "log");
  return key;
}

const ContextKey& trace_key() {
  static const ContextKey key = define_key("framework", "trace");
  return key;
}

const ContextKey& metrics_key() {
  static const ContextKey key = define_key("framework", "metrics");
  return key;
}

void LogService::emit(runtime::LogLevel level, std::string category,
                      std::string message, Value fields) {
  if (observability_ != nullptr) {
    observability_->emit(level, std::move(category), std::move(message),
                         std::move(fields));
  }
}

void LogService::trace(std::string category, std::string message,
                       Value fields) {
  emit(runtime::LogLevel::Trace, std::move(category), std::move(message),
       std::move(fields));
}

void LogService::debug(std::string category, std::string message,
                       Value fields) {
  emit(runtime::LogLevel::Debug, std::move(category), std::move(message),
       std::move(fields));
}

void LogService::info(std::string category, std::string message,
                      Value fields) {
  emit(runtime::LogLevel::Info, std::move(category), std::move(message),
       std::move(fields));
}

void LogService::warn(std::string category, std::string message,
                      Value fields) {
  emit(runtime::LogLevel::Warn, std::move(category), std::move(message),
       std::move(fields));
}

void LogService::error(std::string category, std::string message,
                       Value fields) {
  emit(runtime::LogLevel::Error, std::move(category), std::move(message),
       std::move(fields));
}

std::uint64_t TraceService::start_span(std::string name) {
  std::uint64_t token = 0;
  {
    const std::lock_guard<std::mutex> lock(state_->mu);
    token = state_->next_token++;
    state_->open_spans[token] = name;
  }
  if (observability_ != nullptr) {
    observability_->debug(
        "trace", "span-start:" + name,
        Value::object({{"span", Value::string(name)},
                       {"token", Value::u64(token)}}));
  }
  return token;
}

bool TraceService::end_span(std::uint64_t token) {
  std::optional<std::string> name;
  {
    const std::lock_guard<std::mutex> lock(state_->mu);
    auto it = state_->open_spans.find(token);
    if (it == state_->open_spans.end()) return false;
    name = it->second;
    state_->open_spans.erase(it);
  }
  if (observability_ != nullptr) {
    observability_->debug(
        "trace", "span-end:" + *name,
        Value::object({{"span", Value::string(*name)},
                       {"token", Value::u64(token)}}));
  }
  return true;
}

void MetricsService::inc(const std::string& name, std::int64_t amount) {
  const std::lock_guard<std::mutex> lock(state_->mu);
  state_->counters[name] += amount;
}

void MetricsService::observe(const std::string& name, double value) {
  const std::lock_guard<std::mutex> lock(state_->mu);
  if (std::isfinite(value) && value >= 0) state_->samples[name].push_back(value);
  state_->observations[name] = value;
}

std::int64_t MetricsService::counter(const std::string& name) const {
  const std::lock_guard<std::mutex> lock(state_->mu);
  auto it = state_->counters.find(name);
  return it == state_->counters.end() ? 0 : it->second;
}

std::optional<double> MetricsService::last_observation(
    const std::string& name) const {
  const std::lock_guard<std::mutex> lock(state_->mu);
  auto it = state_->observations.find(name);
  if (it == state_->observations.end()) return std::nullopt;
  return it->second;
}

std::map<std::string, std::int64_t> MetricsService::counters() const {
  const std::lock_guard<std::mutex> lock(state_->mu);
  return state_->counters;
}

std::map<std::string, double> MetricsService::observations() const {
  const std::lock_guard<std::mutex> lock(state_->mu);
  return state_->observations;
}

NoopServices create_noop_services() { return NoopServices{}; }

void ServicePluginBundle::dispose_all() {
  for (auto it = disposers.rbegin(); it != disposers.rend(); ++it) {
    it->dispose();
  }
}

ServicePluginBundle define_service_plugin(Context& context,
                                          Observability& observability) {
  ServicePluginBundle bundle;
  bundle.services.log = LogService(&observability);
  bundle.services.trace = TraceService(&observability);
  bundle.disposers.push_back(
      context.provide(log_key(), Value::string("log-service")));
  bundle.disposers.push_back(
      context.provide(trace_key(), Value::string("trace-service")));
  bundle.disposers.push_back(
      context.provide(metrics_key(), Value::string("metrics-service")));
  return bundle;
}

double percentile99(std::vector<double> values) {
  if (values.empty()) return 0;
  auto index = values.size() - values.size() / 100 - 1;
  std::nth_element(values.begin(), values.begin() + index, values.end());
  return values[index];
}

std::string runtime_status(double delay_ms) {
  return delay_ms >= 100 ? "high" : delay_ms >= 20 ? "medium" : "low";
}

TimeToFirstDraw::TimeToFirstDraw(std::function<double()> now) : now_(std::move(now)) {
  if (!now_) now_ = [] {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
  };
  start_ = now_();
}

void TimeToFirstDraw::mark_draw() {
  if (!elapsed_) elapsed_ = now_() - start_;
}

DevToolsRegistry::Panel& DevToolsRegistry::register_panel(std::string id, std::string title) {
  auto [it, fresh] = panels_.try_emplace(id);
  if (fresh) {
    it->second.id = std::move(id);
    it->second.title = std::move(title);
  }
  return it->second;
}

DevToolsRegistry::Panel* DevToolsRegistry::get(const std::string& id) {
  auto it = panels_.find(id);
  return it == panels_.end() ? nullptr : &it->second;
}

void MetricsService::record(const std::string&, bool affect_stability) {
  std::lock_guard lock(state_->mu);
  auto& s = state_->slo;
  s.stability_errors += affect_stability;
  ++s.total;
  s.error_rate = static_cast<double>(s.stability_errors) / s.total;
}

SloSnapshot MetricsService::slo() const {
  std::lock_guard lock(state_->mu);
  return state_->slo;
}

std::map<std::string, LatencySnapshot> MetricsService::latency() const {
  std::lock_guard lock(state_->mu);
  std::map<std::string, LatencySnapshot> out;
  for (const auto& [name, values] : state_->samples) out[name] = {values.size(), percentile99(values)};
  return out;
}

void MetricsService::observe_context(double live, double peak, double compactions) {
  std::lock_guard lock(state_->mu);
  auto& c = state_->cost;
  c.live_context_tokens = std::max(0.0, std::floor(live));
  c.peak_context_tokens = std::max(c.peak_context_tokens, std::floor(peak));
  c.compaction_count = std::max(0.0, std::floor(compactions));
  auto saved = (c.peak_context_tokens - c.live_context_tokens * 0.8) / 1000000 * 25;
  c.estimated_optimized_cost = std::max(0.0, std::round(saved * 10000) / 10000);
}

CostSnapshot MetricsService::cost() const {
  std::lock_guard lock(state_->mu);
  return state_->cost;
}

Value MetricsService::snapshot_hud(double delay_ms) const {
  auto s = slo();
  auto c = cost();
  auto samples = Value::object({});
  for (const auto& [key, stat] : latency()) {
    samples.set(key, Value::object({{"count", Value::u64(stat.count)}, {"p99", Value::f64(stat.p99)}}));
  }
  auto errors = Value::object({{"total", Value::u64(s.total)},
                               {"stabilityErrors", Value::u64(s.stability_errors)},
                               {"errorRate", Value::f64(s.error_rate)}});
  auto costs = Value::object({{"liveContextTokens", Value::f64(c.live_context_tokens)},
                              {"peakContextTokens", Value::f64(c.peak_context_tokens)},
                              {"compactionCount", Value::f64(c.compaction_count)},
                              {"estimatedOptimizedCost", Value::f64(c.estimated_optimized_cost)},
                              {"model", Value::string(c.model)}});
  return Value::object({{"hud", Value::object({{"status", Value::string(runtime_status(delay_ms))},
                                               {"latency", samples}, {"slo", errors}, {"cost", costs}})}});
}

std::filesystem::path dump_snapshot(const Value& snapshot) {
  namespace fs = std::filesystem;
  auto data = runtime::serialize_json(snapshot);
  if (!data.ok()) throw std::invalid_argument("invalid snapshot");
  auto dir = fs::temp_directory_path() / ("zeta-dump-" + std::to_string(std::random_device{}()));
  if (!fs::create_directory(dir)) throw std::runtime_error("cannot create dump directory");
#ifndef _WIN32
  fs::permissions(dir, fs::perms::owner_all);
#endif
  auto path = dir / "dump.json";
  std::ofstream out(path, std::ios::binary);
#ifndef _WIN32
  fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
#endif
  out << *data.text;
  out.close();
  if (!out) throw std::runtime_error("snapshot write failed");
  return path;
}

Context::Disposer ServicePlugin::install(EffectBridge& bridge, Observability& observability,
                                         const ServicePluginOptions& options) {
  if (installed_->exchange(true)) return Context::Disposer([] {});
  auto before = observability.redact_rules();
  auto rules = before;
  if (options.redactors) {
    rules.insert(rules.end(), options.redactors->begin(), options.redactors->end());
  } else {
    rules.push_back({R"((?:api[_-]?key|token|secret|password|authorization)\s*[:=]\s*\S+)",
                     "$1=<redacted>", true, true});
  }
  std::function<void()> stop;
  if (options.span_from_effect) stop = bridge.on_effect(options.span_from_effect);
  if (!observability.set_redact_rules(std::move(rules))) {
    if (stop) stop();
    installed_->store(false);
    throw std::invalid_argument("invalid service redaction rule");
  }
  return Context::Disposer([state = installed_, &observability, before = std::move(before), stop] {
    observability.set_redact_rules(before);
    if (stop) stop();
    state->store(false);
  });
}

}  // namespace zeta::framework