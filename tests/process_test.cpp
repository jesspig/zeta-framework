#include "test_framework.hpp"

#include <iostream>

#include "zeta/framework/process.hpp"

using namespace zeta::framework;

int main() {
  ProcessSupervisor supervisor;

  // Start + handshake + echo round-trip.
  {
    auto started = supervisor.start("host-a", PROCESS_HOST_PATH);
    CHECK(started.ok);
    CHECK(started.result.has_value());
    if (started.result) {
      CHECK(started.result->is_string());
      if (started.result->as_string()) {
        CHECK_EQ(*started.result->as_string(), std::string("pong"));
      }
    }
    CHECK(supervisor.is_running("host-a"));
    if (auto rec = supervisor.record("host-a")) {
      CHECK(rec->state == LoadState::Loaded);
    } else {
      CHECK(false);
    }
    Value params = Value::object({{"n", Value::i64(7)},
                                  {"s", Value::string("echo-me")}});
    auto echoed = supervisor.request("host-a", "echo", params);
    CHECK(echoed.ok);
    CHECK(echoed.result.has_value());
    if (echoed.result) CHECK(*echoed.result == params);

    // Unknown method is a per-request error; the child stays alive.
    auto unknown = supervisor.request("host-a", "bogus-method");
    CHECK(!unknown.ok);
    CHECK(unknown.message.find("unknown method") != std::string::npos);
    CHECK(supervisor.is_running("host-a"));
    CHECK(supervisor.request("host-a", "ping").ok);
  }

  // Crash injection: the child dies mid-request; the supervisor
  // records the failure and the host process keeps serving.
  {
    auto crashed = supervisor.request("host-a", "crash");
    CHECK(!crashed.ok);
    CHECK_EQ(crashed.error_code, std::string("E-LOAD-02"));
    std::cout << "process-crash scenario: request outcome ok=" << crashed.ok
              << " code=" << crashed.error_code
              << " message=" << crashed.message << "\n";
    CHECK(!supervisor.is_running("host-a"));
    if (auto rec = supervisor.record("host-a")) {
      CHECK(rec->state == LoadState::Failed);
      CHECK(rec->exit_code.has_value());
      if (rec->exit_code) CHECK_EQ(*rec->exit_code, 42);
      CHECK(rec->detail.find("42") != std::string::npos);
    } else {
      CHECK(false);
    }
    // Requests to the dead child fail cleanly, without offerings.
    CHECK(!supervisor.request("host-a", "ping").ok);

    // The host survived: a replacement child starts and serves.
    auto restarted = supervisor.start("host-b", PROCESS_HOST_PATH);
    CHECK(restarted.ok);
    CHECK(supervisor.request("host-b", "ping").ok);
    Value params = Value::object({{"alive", Value::boolean(true)}});
    auto echoed = supervisor.request("host-b", "echo", params);
    CHECK(echoed.ok);
    if (echoed.result) CHECK(*echoed.result == params);
    std::cout << "process-crash scenario: replacement child host-b ping+echo ok, "
                 "host process alive\n";
  }

  // Graceful stop: shutdown frame, record back to Discovered.
  {
    CHECK(supervisor.stop("host-b"));
    CHECK(!supervisor.is_running("host-b"));
    if (auto rec = supervisor.record("host-b")) {
      CHECK(rec->state == LoadState::Discovered);
      CHECK(rec->exit_code.has_value());
      if (rec->exit_code) CHECK_EQ(*rec->exit_code, 0);
    } else {
      CHECK(false);
    }
    CHECK(!supervisor.stop("host-b"));
    CHECK(!supervisor.stop("never-existed"));
    CHECK(!supervisor.record("never-existed").has_value());
  }

  // Spawn failure is a clean Failed record, not a crash.
  {
    auto failed = supervisor.start("host-missing", "/nonexistent/zf-no-such-runner");
    CHECK(!failed.ok);
    if (auto rec = supervisor.record("host-missing")) {
      CHECK(rec->state == LoadState::Failed);
    } else {
      CHECK(false);
    }
  }

  // Repeated start/stop cycles leave no residue.
  for (int i = 0; i < 5; ++i) {
    const std::string id = "cycle-" + std::to_string(i);
    CHECK(supervisor.start(id, PROCESS_HOST_PATH).ok);
    CHECK(supervisor.request(id, "ping").ok);
    CHECK(supervisor.stop(id));
    CHECK(!supervisor.is_running(id));
  }

  CHECK_EQ(supervisor.records().size(), std::size_t{8});
  return zftest::finish();
}
