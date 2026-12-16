#include "telemetry_internal.hpp"
#include <condition_variable>
#include <deque>
#include <thread>

namespace zeta::framework {
Value span_value(const OtlpSpan& span) {
  auto attrs = Value::object({});
  for (const auto& [key, value] : span.attributes) attrs.set(key, Value::string(value));
  auto out = Value::object({{"traceId", Value::string(span.trace_id)},
                            {"spanId", Value::string(span.span_id)},
                            {"name", Value::string(span.name)},
                            {"startTimeUnixNano", Value::string(span.start_time_unix_nano)},
                            {"endTimeUnixNano", Value::string(span.end_time_unix_nano)},
                            {"attributes", attrs}});
  if (span.parent_span_id) out.set("parentSpanId", Value::string(*span.parent_span_id));
  return out;
}

struct SpanCollector::State {
  SpanCollectorOptions options;
  std::string trace_id = detail::random_hex(16);
  std::mutex mu;
  std::condition_variable changed;
  std::deque<OtlpSpan> records;
  std::deque<std::vector<OtlpSpan>> pending;
  bool exporting = false, stopped = false;
  std::thread worker;

  explicit State(SpanCollectorOptions opts) : options(std::move(opts)) {
    if (!options.max_recorded_spans || !options.max_pending_batches)
      throw std::invalid_argument("invalid collector limits");
    if (options.pipeline || options.exporter) worker = std::thread([this] { drain(); });
  }

  ~State() {
    {
      std::lock_guard lock(mu);
      stopped = true;
      changed.notify_all();
    }
    if (worker.joinable()) worker.join();
  }

  void report(const std::string& error) const {
    try {
      if (options.on_export_failure) options.on_export_failure(error);
    } catch (...) {
      // Keep collecting if diagnostics fail.
    }
  }

  void record(const EffectMeta& meta) {
    std::vector<OtlpSpan> batch;
    std::map<std::string, std::string> ids;
    for (const auto& item : spans_from_effect_meta(meta)) {
      auto& id = ids[item.span_id];
      id = detail::random_hex(8);
      std::optional<std::string> parent;
      if (item.parent_id) parent = ids.at(*item.parent_id);
      batch.push_back({trace_id, id, parent, item.name, detail::nano_clock(), detail::nano_clock(),
                       {{"effect.label", item.name}}});
    }
    std::unique_lock lock(mu);
    for (const auto& span : batch) {
      records.push_back(span);
      if (records.size() > options.max_recorded_spans) records.pop_front();
    }
    if (!options.pipeline && !options.exporter) return;
    if (pending.size() + exporting >= options.max_pending_batches) {
      lock.unlock();
      report("TELEMETRY_SPAN_EXPORT_QUEUE_FULL");
      return;
    }
    pending.push_back(std::move(batch));
    changed.notify_all();
  }

  void drain() {
    std::unique_lock lock(mu);
    for (;;) {
      changed.wait(lock, [&] { return stopped || !pending.empty(); });
      if (pending.empty()) return;
      auto batch = std::move(pending.front());
      pending.pop_front();
      exporting = true;
      lock.unlock();
      try {
        if (options.pipeline) {
          for (const auto& span : batch) {
            if (!options.pipeline->enqueue(span_value(span))) report("TELEMETRY_PIPELINE_REJECTED");
          }
        } else {
          auto result = options.exporter(batch);
          if (!result.ok) report(result.error);
        }
      } catch (const std::exception& ex) {
        report(ex.what());
      } catch (...) {
        report("TELEMETRY_EXPORT_FAILED");
      }
      lock.lock();
      exporting = false;
      changed.notify_all();
    }
  }
};

SpanCollector::SpanCollector(EffectBridge& bridge, SpanCollectorOptions options)
    : state_(std::make_shared<State>(std::move(options))) {
  stop_ = bridge.on_effect([weak = std::weak_ptr<State>(state_)](const EffectMeta& meta) {
    if (auto state = weak.lock()) state->record(meta);
  });
}

SpanCollector::~SpanCollector() { dispose(); }

void SpanCollector::dispose() { stop_(); }

std::vector<OtlpSpan> SpanCollector::spans() const {
  std::lock_guard lock(state_->mu);
  return {state_->records.begin(), state_->records.end()};
}

void SpanCollector::flush() {
  std::unique_lock lock(state_->mu);
  state_->changed.wait(lock, [&] { return !state_->exporting && state_->pending.empty(); });
  lock.unlock();
  if (state_->options.pipeline) state_->options.pipeline->flush();
}

}  // namespace zeta::framework
