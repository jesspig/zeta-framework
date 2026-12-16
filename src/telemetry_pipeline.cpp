#include "zeta/framework/observability.hpp"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <random>
#include <thread>

namespace zeta::framework {
struct TelemetryPipeline::State {
  TelemetryPipelineOptions options;
  std::mutex mu;
  std::condition_variable changed;
  std::deque<SpoolEntry> queue;
  std::set<std::string> blocked, scheduled;
  std::size_t in_flight = 0, acks = 0;
  bool accepting = true, started = false, stopping = false;
  std::thread worker;
  std::once_flag stopped;

  explicit State(TelemetryPipelineOptions config) : options(std::move(config)) {
    if (!options.exporter || !options.max_batch_size || options.max_batch_size > options.max_queue_size ||
        options.max_in_flight != 1 || !options.max_attempts || !options.compact_every_ack ||
        !std::isfinite(options.initial_backoff_ms) || !std::isfinite(options.max_backoff_ms) ||
        options.initial_backoff_ms < 0 || options.max_backoff_ms < options.initial_backoff_ms)
      throw std::invalid_argument("invalid telemetry pipeline bounds or exporter");
    if (!options.random) options.random = [] {
      thread_local std::mt19937 rng(std::random_device{}());
      return std::generate_canonical<double, 32>(rng);
    };
    if (!options.sleep) options.sleep = [](double ms) {
      std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(ms));
    };
    worker = std::thread([this] { drain(); });
  }

  void report(const std::string& reason, const ExportResult& result, const SpoolEntry& item = {}) const {
    try {
      if (options.on_failure) options.on_failure({reason, result, item});
    } catch (...) {
      // Observer failures cannot stop delivery.
    }
  }

  std::size_t occupied() const { return queue.size() + in_flight; }

  std::size_t recover_locked(std::unique_lock<std::mutex>& lock) {
    if (!options.spool || occupied() >= options.max_queue_size || blocked.size() >= options.max_queue_size)
      return 0;
    auto exclude = scheduled;
    exclude.insert(blocked.begin(), blocked.end());
    try {
      auto items = options.spool->load(options.max_queue_size - occupied(), exclude);
      for (auto& item : items) {
        scheduled.insert(item.id);
        queue.push_back(std::move(item));
      }
      changed.notify_all();
      return items.size();
    } catch (const std::exception& ex) {
      lock.unlock();
      report("spool_recovery_failed", {false, false, ex.what()});
      lock.lock();
      return 0;
    }
  }

  void ensure_started(std::unique_lock<std::mutex>& lock) {
    if (started) return;
    started = true;
    recover_locked(lock);
  }

  void compact(const SpoolEntry& item = {}) {
    try {
      options.spool->compact();
    } catch (const std::exception& ex) {
      report("spool_compact_failed", {false, false, ex.what()}, item);
    }
  }

  ExportResult deliver(const std::vector<SpoolEntry>& batch) {
    std::vector<Value> items;
    for (const auto& entry : batch) items.push_back(entry.value);
    double delay = options.initial_backoff_ms;
    for (std::size_t attempt = 1;; ++attempt) {
      ExportResult result;
      try {
        result = options.exporter(items);
        if (result.ok && options.spool) {
          for (const auto& entry : batch) {
            options.spool->ack(entry.id);
            if (++acks >= options.compact_every_ack) {
              acks = 0;
              compact(entry);
            }
          }
        }
      } catch (const std::exception& ex) {
        result = {false, true, ex.what()};
      } catch (...) {
        result = {false, true, "TELEMETRY_EXPORT_FAILED"};
      }
      if (result.ok || !result.retryable || attempt >= options.max_attempts) return result;
      try {
        auto jitter = std::clamp(options.random(), 0.0, 1.0) * delay;
        options.sleep(std::max(result.retry_after_ms, std::min(options.max_backoff_ms, delay + jitter)));
        delay = std::min(options.max_backoff_ms, delay * 2);
      } catch (...) {
        return {false, true, "TELEMETRY_BACKOFF_FAILED"};
      }
    }
  }

  void drain() {
    std::unique_lock lock(mu);
    for (;;) {
      changed.wait(lock, [&] { return stopping || !queue.empty(); });
      if (stopping && queue.empty()) return;
      std::vector<SpoolEntry> batch;
      while (!queue.empty() && batch.size() < options.max_batch_size) {
        batch.push_back(std::move(queue.front()));
        queue.pop_front();
      }
      in_flight = batch.size();
      lock.unlock();
      const auto result = deliver(batch);
      if (!result.ok) for (const auto& entry : batch) report("export_failed", result, entry);
      lock.lock();
      for (const auto& entry : batch) {
        scheduled.erase(entry.id);
        if (!result.ok && !entry.id.empty() && blocked.size() < options.max_queue_size)
          blocked.insert(entry.id);
      }
      in_flight = 0;
      if (queue.empty()) recover_locked(lock);
      changed.notify_all();
    }
  }
};

TelemetryPipeline::TelemetryPipeline(TelemetryPipelineOptions options)
    : state_(std::make_unique<State>(std::move(options))) {}

TelemetryPipeline::~TelemetryPipeline() { shutdown(); }

void TelemetryPipeline::start() {
  auto& s = *state_;
  std::unique_lock lock(s.mu);
  if (!s.accepting) throw std::runtime_error("TELEMETRY_PIPELINE_SHUTDOWN");
  s.ensure_started(lock);
}

std::size_t TelemetryPipeline::recover() {
  auto& s = *state_;
  std::unique_lock lock(s.mu);
  if (!s.accepting) return 0;
  s.ensure_started(lock);
  return s.recover_locked(lock);
}

bool TelemetryPipeline::enqueue(Value value) {
  auto& s = *state_;
  std::unique_lock lock(s.mu);
  auto reject = [&](std::string reason, std::string error) {
    lock.unlock();
    s.report(reason, {false, false, error}, {{}, value});
    return false;
  };
  if (s.accepting) s.ensure_started(lock);
  if (!s.accepting) return reject("shutdown", "TELEMETRY_PIPELINE_SHUTDOWN");
  if (s.occupied() >= s.options.max_queue_size) return reject("queue_full", "TELEMETRY_QUEUE_FULL");
  try {
    auto entry = s.options.spool ? s.options.spool->enqueue(value) : SpoolEntry{{}, value};
    if (!entry.id.empty()) s.scheduled.insert(entry.id);
    s.queue.push_back(std::move(entry));
  } catch (const std::exception& ex) {
    return reject("spool_failed", ex.what());
  }
  s.changed.notify_all();
  return true;
}

void TelemetryPipeline::flush() {
  auto& s = *state_;
  std::unique_lock lock(s.mu);
  if (s.stopping) return;
  s.ensure_started(lock);
  s.recover_locked(lock);
  s.changed.wait(lock, [&] { return !s.occupied(); });
  if (s.acks) {
    s.acks = 0;
    lock.unlock();
    s.compact();
  }
}

void TelemetryPipeline::shutdown() {
  auto& s = *state_;
  std::call_once(s.stopped, [&] {
    {
      std::lock_guard lock(s.mu);
      s.accepting = false;
    }
    flush();
    {
      std::lock_guard lock(s.mu);
      s.stopping = true;
      s.changed.notify_all();
    }
    s.worker.join();
  });
}

TelemetryStats TelemetryPipeline::stats() const {
  auto& s = *state_;
  std::lock_guard lock(s.mu);
  return {s.occupied(), s.in_flight, 1, s.accepting};
}

}  // namespace zeta::framework
