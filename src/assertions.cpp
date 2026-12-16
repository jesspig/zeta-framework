#include "zeta/framework/assertions.hpp"

#include <chrono>
#include <stdexcept>
#include <thread>
#include <utility>

#include "zeta/runtime/json.hpp"

namespace zeta::framework {
namespace {

std::string describe_snapshot_value(const SnapshotValue& value) {
  if (!value.has_value()) return "undefined";
  auto text = runtime::serialize_json(*value);
  return text.ok() ? *text.text : std::string("<unserializable>");
}

std::vector<std::string> snapshot_mismatch(const Snapshot& expected,
                                          const Snapshot& actual) {
  std::vector<std::string> diff;
  for (const auto& entry : expected) {
    auto it = actual.find(entry.first);
    const bool present = it != actual.end() && it->second.has_value();
    const bool want_present = entry.second.has_value();
    if (!want_present) {
      if (present) diff.push_back(entry.first);
      continue;
    }
    if (!present || !(it->second.value() == entry.second.value())) {
      diff.push_back(entry.first);
    }
  }
  return diff;
}

std::string describe_diff(const std::vector<std::string>& diff,
                          const Snapshot& expected, const Snapshot& actual) {
  std::string out;
  for (const auto& key : diff) {
    if (!out.empty()) out += " | ";
    auto expected_it = expected.find(key);
    auto actual_it = actual.find(key);
    out += key + ": expected=" +
           describe_snapshot_value(expected_it == expected.end()
                                       ? std::nullopt
                                       : expected_it->second) +
           " actual=" +
           describe_snapshot_value(actual_it == actual.end()
                                       ? std::nullopt
                                       : actual_it->second);
  }
  return out;
}

struct SnapshotPoll {
  Snapshot last;
  std::vector<std::string> pending;
  long long elapsed_ms = 0;
  std::vector<Snapshot> samples;
};

SnapshotPoll poll_snapshot(const std::function<Snapshot()>& probe,
                           const Snapshot& expected, PollOptions options) {
  const int interval_ms = options.interval_ms < 1 ? 1 : options.interval_ms;
  const auto steady_start = std::chrono::steady_clock::now();
  auto clock = [&]() -> long long {
    if (options.now_ms) return options.now_ms();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - steady_start)
        .count();
  };
  const long long started = clock();
  SnapshotPoll result;
  for (;;) {
    result.last = probe();
    result.samples.push_back(result.last);
    result.pending = snapshot_mismatch(expected, result.last);
    result.elapsed_ms = clock() - started;
    if (result.pending.empty() || result.elapsed_ms >= options.timeout_ms) {
      return result;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
  }
}

bool poll_until(const std::function<bool()>& probe, int timeout_ms,
                int interval_ms) {
  if (interval_ms < 1) interval_ms = 1;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
  while (true) {
    bool held = false;
    try {
      held = probe();
    } catch (...) {
      held = false;
    }
    if (held) return true;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
  }
}

}  // namespace

bool poll_until_quiescent(const std::function<bool()>& probe,
                          int timeout_ms, int interval_ms) {
  return poll_until(probe, timeout_ms, interval_ms);
}

void assert_quiescent(const std::function<bool()>& probe, int timeout_ms,
                      int interval_ms) {
  if (!poll_until(probe, timeout_ms, interval_ms)) {
    throw std::runtime_error("assert_quiescent timed out after " +
                             std::to_string(timeout_ms) + "ms");
  }
}

QuiescenceReport observe_quiescence(const std::function<Snapshot()>& probe,
                                    const Snapshot& expected,
                                    PollOptions options) {
  SnapshotPoll polled = poll_snapshot(probe, expected, options);
  QuiescenceReport report;
  report.settled = polled.pending.empty();
  report.elapsed_ms = polled.elapsed_ms;
  report.expected = expected;
  report.last = std::move(polled.last);
  report.pending = std::move(polled.pending);
  report.samples = std::move(polled.samples);
  return report;
}

QuiescenceReport assert_quiescent(const std::function<Snapshot()>& probe,
                                  const Snapshot& expected,
                                  PollOptions options) {
  QuiescenceReport report = observe_quiescence(probe, expected, options);
  if (!report.settled) {
    throw std::runtime_error(
        "QUIESCENCE_TIMEOUT: " +
        describe_diff(report.pending, report.expected, report.last) + " (" +
        std::to_string(report.elapsed_ms) + "ms)");
  }
  return report;
}

Snapshot assert_no_residue(const Snapshot& before,
                           const std::function<Snapshot()>& after,
                           const std::vector<std::string>& keys,
                           PollOptions options) {
  Snapshot expected;
  for (const auto& key : keys) {
    auto it = before.find(key);
    expected[key] = it == before.end() ? std::nullopt : it->second;
  }
  SnapshotPoll polled = poll_snapshot(after, expected, options);
  if (!polled.pending.empty()) {
    throw std::runtime_error(
        "RESIDUE_DETECTED: " +
        describe_diff(polled.pending, expected, polled.last) + " (" +
        std::to_string(polled.elapsed_ms) + "ms)");
  }
  return polled.last;
}

bool poll_until_no_residue(const std::function<bool()>& probe,
                           int timeout_ms, int interval_ms) {
  return poll_until(probe, timeout_ms, interval_ms);
}

void assert_no_residue(const std::function<bool()>& probe, int timeout_ms,
                       int interval_ms) {
  if (!poll_until(probe, timeout_ms, interval_ms)) {
    throw std::runtime_error("assert_no_residue timed out after " +
                             std::to_string(timeout_ms) + "ms");
  }
}

DisposeObserver::Fn DisposeObserver::wrap(Fn fn) {
  return [this, fn = std::move(fn)] {
    {
      const std::lock_guard<std::mutex> lock(mu_);
      ++calls_;
    }
    try {
      if (fn) fn();
    } catch (const std::exception& error) {
      const std::lock_guard<std::mutex> lock(mu_);
      errors_.push_back(error.what());
    } catch (...) {
      const std::lock_guard<std::mutex> lock(mu_);
      errors_.push_back("unknown exception");
    }
  };
}

int DisposeObserver::calls() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return calls_;
}

std::vector<std::string> DisposeObserver::errors() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return errors_;
}

void DisposeObserver::assert_once() const {
  const std::lock_guard<std::mutex> lock(mu_);
  if (calls_ != 1) {
    throw std::runtime_error("DISPOSE_CALL_COUNT: expected=1 actual=" +
                             std::to_string(calls_));
  }
  if (!errors_.empty()) {
    throw std::runtime_error("DISPOSE_FAILED: " + errors_.front());
  }
}

std::optional<std::string> DisposeObserver::invoke_once(Fn fn) {
  auto wrapped = wrap(std::move(fn));
  wrapped();
  assert_once();
  const std::lock_guard<std::mutex> lock(mu_);
  if (errors_.empty()) return std::nullopt;
  return errors_.front();
}

}  // namespace zeta::framework
