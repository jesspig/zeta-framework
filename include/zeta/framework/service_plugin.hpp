#pragma once

// Service plugin (IF-05): the log/trace/metrics service keys, facade
// backed implementations, and noop counterparts. define_service_plugin
// provides all three keys into a Context; disposing the bundle
// restores whatever bindings preceded it.

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/framework/context.hpp"
#include "zeta/framework/observability.hpp"

namespace zeta::framework {

const ContextKey& log_key();
const ContextKey& trace_key();
const ContextKey& metrics_key();

class LogService {
 public:
  LogService() = default;
  explicit LogService(Observability* observability)
      : observability_(observability) {}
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

 private:
  Observability* observability_ = nullptr;
};

class TraceService {
 public:
  TraceService() = default;
  explicit TraceService(Observability* observability)
      : observability_(observability) {}
  std::uint64_t start_span(std::string name);
  bool end_span(std::uint64_t token);

 private:
  Observability* observability_ = nullptr;
  struct State {
    mutable std::mutex mu;
    std::map<std::uint64_t, std::string> open_spans;
    std::uint64_t next_token = 1;
  };
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

class MetricsService {
 public:
  void inc(const std::string& name, std::int64_t amount = 1);
  void observe(const std::string& name, double value);
  std::int64_t counter(const std::string& name) const;
  std::optional<double> last_observation(const std::string& name) const;
  std::map<std::string, std::int64_t> counters() const;
  std::map<std::string, double> observations() const;

 private:
  struct State {
    mutable std::mutex mu;
    std::map<std::string, std::int64_t> counters;
    std::map<std::string, double> observations;
  };
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

class NoopLogService {
 public:
  void emit(runtime::LogLevel, std::string, std::string,
            Value = Value::object({})) {}
  void trace(std::string, std::string, Value = Value::object({})) {}
  void debug(std::string, std::string, Value = Value::object({})) {}
  void info(std::string, std::string, Value = Value::object({})) {}
  void warn(std::string, std::string, Value = Value::object({})) {}
  void error(std::string, std::string, Value = Value::object({})) {}
};

class NoopTraceService {
 public:
  std::uint64_t start_span(std::string) { return 0; }
  bool end_span(std::uint64_t) { return false; }
};

class NoopMetricsService {
 public:
  void inc(const std::string&, std::int64_t = 1) {}
  void observe(const std::string&, double) {}
  std::int64_t counter(const std::string&) const { return 0; }
  std::optional<double> last_observation(const std::string&) const {
    return std::nullopt;
  }
};

struct ServicePlugin {
  LogService log;
  TraceService trace;
  MetricsService metrics;
};

struct NoopServices {
  NoopLogService log;
  NoopTraceService trace;
  NoopMetricsService metrics;
};

NoopServices create_noop_services();

struct ServicePluginBundle {
  ServicePlugin services;
  std::vector<Context::Disposer> disposers;
  void dispose_all();
};

ServicePluginBundle define_service_plugin(Context& context,
                                          Observability& observability);

}  // namespace zeta::framework