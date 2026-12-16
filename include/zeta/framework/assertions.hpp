#pragma once

// Polling assertions and dispose observation (IF-05 companion):
// quiescence and residue probes used by embedders and tests to wait
// for asynchronous settling without fixed sleeps.

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/framework/objects.hpp"

namespace zeta::framework {

// Snapshot probes mirror the TS assertions: a key present with a value
// must match exactly; a key present without a value (nullopt) represents
// undefined and must be absent from the probe result.
using SnapshotValue = std::optional<Value>;
using Snapshot = std::map<std::string, SnapshotValue>;

struct PollOptions {
  int timeout_ms = 1000;
  int interval_ms = 10;
  // Optional injected clock in milliseconds; defaults to steady time.
  std::function<long long()> now_ms;
};

struct QuiescenceReport {
  bool settled = false;
  long long elapsed_ms = 0;
  Snapshot expected;
  Snapshot last;
  std::vector<std::string> pending;
  std::vector<Snapshot> samples;
};

// Polls until every expected key matches or the timeout elapses.
QuiescenceReport observe_quiescence(const std::function<Snapshot()>& probe,
                                    const Snapshot& expected,
                                    PollOptions options = {});

// Same as observe_quiescence but throws QUIESCENCE_TIMEOUT when unsettled.
QuiescenceReport assert_quiescent(const std::function<Snapshot()>& probe,
                                  const Snapshot& expected,
                                  PollOptions options = {});

// Polls until the listed keys return to their pre-dispose values; throws
// RESIDUE_DETECTED on timeout and returns the settled snapshot.
Snapshot assert_no_residue(const Snapshot& before,
                           const std::function<Snapshot()>& after,
                           const std::vector<std::string>& keys,
                           PollOptions options = {});

// Polls probe until it returns true or the timeout elapses. Returns
// true when the probe held within the timeout.
bool poll_until_quiescent(const std::function<bool()>& probe,
                          int timeout_ms = 5000, int interval_ms = 10);

// Throws std::runtime_error when the probe never holds in time.
void assert_quiescent(const std::function<bool()>& probe,
                      int timeout_ms = 5000, int interval_ms = 10);

// Same polling shape for cleanup/residue checks (probe true means no
// residue remains).
bool poll_until_no_residue(const std::function<bool()>& probe,
                           int timeout_ms = 5000, int interval_ms = 10);
void assert_no_residue(const std::function<bool()>& probe,
                       int timeout_ms = 5000, int interval_ms = 10);

// Wraps a dispose callable, counting invocations and collecting
// error texts instead of letting exceptions escape the disposal path.
class DisposeObserver {
 public:
  using Fn = std::function<void()>;
  Fn wrap(Fn fn);
  int calls() const;
  std::vector<std::string> errors() const;
  // Throws DISPOSE_CALL_COUNT when calls() != 1, or DISPOSE_FAILED when
  // the single dispose collected an error.
  void assert_once() const;
  // Wraps and invokes fn once, asserts exactly-once success, and
  // returns the first collected error text (none on success).
  std::optional<std::string> invoke_once(Fn fn);

 private:
  mutable std::mutex mu_;
  int calls_ = 0;
  std::vector<std::string> errors_;
};

}  // namespace zeta::framework
