#pragma once

// Out-of-process supervision (IF-02 second track): spawns a runner
// executable per extension and exchanges length-free JSON lines
// (one JSON object per line) over its stdin/stdout. A child crash
// (nonzero exit, signal, EOF mid-request, timeout) is contained: the
// record is marked Failed with the exit detail, the child is reaped,
// and the host keeps serving other extensions. Stop is graceful
// first (shutdown frame) and terminating second (AC-03 / NFR-02).

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/framework/manifest.hpp"
#include "zeta/framework/objects.hpp"

namespace zeta::framework {

struct ProcessRecord {
  std::string id;
  LoadState state = LoadState::Discovered;
  std::string detail;
  std::string runner_path;
  std::optional<int> exit_code;
};

struct ProcessOutcome {
  bool ok = false;
  std::string error_code;
  std::string message;
  std::optional<Value> result;
};

class ProcessSupervisor {
 public:
  ProcessSupervisor() = default;
  ~ProcessSupervisor();
  ProcessSupervisor(const ProcessSupervisor&) = delete;
  ProcessSupervisor& operator=(const ProcessSupervisor&) = delete;

  // Spawns the runner and handshakes with a ping frame. Starting an
  // already-running id is an idempotent success.
  ProcessOutcome start(std::string id, std::string runner_path);
  ProcessOutcome request(const std::string& id, std::string method,
                         Value params = Value::object({}),
                         int timeout_ms = 5000);
  // Graceful shutdown frame, then termination if needed. Returns true
  // when the process is gone afterwards. Unknown ids return false.
  bool stop(const std::string& id);
  bool is_running(const std::string& id);
  std::optional<ProcessRecord> record(const std::string& id) const;
  std::vector<ProcessRecord> records() const;

 private:
  struct Child;
  struct RoundtripResult {
    bool ok = false;
    bool crashed = false;
    bool timed_out = false;
    int exit_code = 0;
    Value result;
    std::string error_message;
  };
  static bool poll_exit(Child& child, int timeout_ms, int& exit_code);
  static void terminate_child(Child& child);
  static void close_handles(Child& child);
  static void reader_loop(Child* child);
  static RoundtripResult call_child(Child& child, const std::string& method,
                                     const Value& params, int timeout_ms);
  std::unique_ptr<Child> spawn_child(const std::string& id,
                                     const std::string& runner_path,
                                     std::string& error);
  void close_child(std::shared_ptr<Child> child);
  std::map<std::string, std::shared_ptr<Child>> children_;
  std::map<std::string, ProcessRecord> records_;
  mutable std::mutex mu_;
};

}  // namespace zeta::framework