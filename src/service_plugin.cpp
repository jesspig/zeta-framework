#include "zeta/framework/service_plugin.hpp"

#include <utility>

namespace zeta::framework {

const ContextKey& log_key() {
  static const ContextKey key = define_key("log", "framework");
  return key;
}

const ContextKey& trace_key() {
  static const ContextKey key = define_key("trace", "framework");
  return key;
}

const ContextKey& metrics_key() {
  static const ContextKey key = define_key("metrics", "framework");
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

}  // namespace zeta::framework