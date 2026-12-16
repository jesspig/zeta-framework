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

struct SloSnapshot {
  std::size_t total = 0, stability_errors = 0;
  double error_rate = 0;
};
struct LatencySnapshot { std::size_t count; double p99; };
struct CostSnapshot {
  double live_context_tokens = 0, peak_context_tokens = 0, compaction_count = 0;
  double estimated_optimized_cost = 0;
  std::string model = "linear-interpolation arXiv:2611.05306 Appendix B (r=0.20, Opus $25/M, GPT $20/M)；估算模型，非实测账单";
};

double percentile99(std::vector<double> values);
std::string runtime_status(double delay_ms);
std::filesystem::path dump_snapshot(const Value& snapshot);

class TimeToFirstDraw {
 public:
  explicit TimeToFirstDraw(std::function<double()> now = {});
  void mark_draw();
  std::optional<double> value() const { return elapsed_; }
 private:
  std::function<double()> now_;
  double start_;
  std::optional<double> elapsed_;
};

class DevToolsRegistry {
 public:
  struct Panel {
    std::string id, title;
    void set(std::string key, std::string value) { values_[key] = std::move(value); }
    TelemetryAttributes entries() const { return values_; }
   private:
    TelemetryAttributes values_;
  };
  Panel& register_panel(std::string id, std::string title);
  Panel* get(const std::string& id);
 private:
  std::map<std::string, Panel> panels_;
};

class MetricsService {
 public:
  void inc(const std::string& name, std::int64_t amount = 1);
  void observe(const std::string& name, double value);
  std::int64_t counter(const std::string& name) const;
  std::optional<double> last_observation(const std::string& name) const;
  std::map<std::string, std::int64_t> counters() const;
  void record(const std::string& code, bool affect_stability);
  SloSnapshot slo() const;
  std::map<std::string, LatencySnapshot> latency() const;
  void observe_context(double live, double peak, double compactions);
  CostSnapshot cost() const;
  Value snapshot_hud(double delay_ms) const;
  std::map<std::string, double> observations() const;

 private:
  struct State {
    mutable std::mutex mu;
    std::map<std::string, std::int64_t> counters;
    SloSnapshot slo;
    CostSnapshot cost;
    std::map<std::string, std::vector<double>> samples;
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
  std::string trace_id = "noop";
  Span span(std::string name, std::optional<std::string> parent = {}) const {
    return {"noop", std::move(parent), std::move(name)};
  }
  std::uint64_t start_span(std::string) { return 0; }
  bool end_span(std::uint64_t) { return false; }
};

class NoopMetricsService {
 public:
  void increment(const std::string&, double = 1) {}
  std::map<std::string, double> snapshot() const { return {}; }
  void inc(const std::string&, std::int64_t = 1) {}
  void observe(const std::string&, double) {}
  std::int64_t counter(const std::string&) const { return 0; }
  std::optional<double> last_observation(const std::string&) const {
    return std::nullopt;
  }
};

struct ServicePluginOptions {
  std::optional<std::vector<RedactRule>> redactors;
  EffectBridge::Handler span_from_effect;
};

struct ServicePlugin {
  LogService log;
  TraceService trace;
  MetricsService metrics;
  Context::Disposer install(EffectBridge& bridge, Observability& observability,
                            const ServicePluginOptions& options = {});
  bool installed() const { return installed_->load(); }
 private:
  std::shared_ptr<std::atomic<bool>> installed_ = std::make_shared<std::atomic<bool>>(false);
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