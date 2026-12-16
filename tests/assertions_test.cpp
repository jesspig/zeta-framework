#include "test_framework.hpp"

#include <atomic>
#include <stdexcept>
#include <thread>

#include "zeta/framework/assertions.hpp"

using namespace zeta::framework;

int main() {
  // Immediate-true probe passes at once.
  CHECK(poll_until_quiescent([] { return true; }, 100, 1));

  // Probe that becomes true asynchronously is awaited.
  {
    std::atomic<int> state{0};
    std::thread worker([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      state.store(1);
    });
    CHECK(poll_until_quiescent([&] { return state.load() == 1; }, 2000, 5));
    worker.join();
  }

  // Timeout returns false; the assert form throws.
  CHECK(!poll_until_quiescent([] { return false; }, 60, 10));
  {
    bool threw = false;
    try {
      assert_quiescent([] { return false; }, 60, 10);
    } catch (const std::runtime_error& error) {
      threw = true;
      CHECK(std::string(error.what()).find("timed out") != std::string::npos);
    }
    CHECK(threw);
  }
  {
    bool threw = false;
    try {
      assert_no_residue([] { return false; }, 60, 10);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    CHECK(threw);
    CHECK(poll_until_no_residue([] { return true; }, 100, 1));
  }

  // assert_quiescent passes silently when the probe holds.
  assert_quiescent([] { return true; }, 100, 1);
  CHECK(true);

  // DisposeObserver counts calls and collects errors without escaping.
  {
    DisposeObserver observer;
    int calls = 0;
    auto counted = observer.wrap([&] { ++calls; });
    auto failing = observer.wrap([] { throw std::runtime_error("dispose broke"); });
    counted();
    counted();
    failing();
    CHECK_EQ(calls, 2);
    CHECK_EQ(observer.calls(), 3);
    CHECK_EQ(observer.errors().size(), std::size_t{1});
    if (!observer.errors().empty()) {
      CHECK_EQ(observer.errors()[0], std::string("dispose broke"));
    }
  }

  // Snapshot quiescence: mismatches are reported until the probe settles.
  {
    int tick = 0;
    Snapshot expected;
    expected["active"] = Value::i64(0);
    expected["closed"] = Value::boolean(true);
    Snapshot last;
    last["active"] = Value::i64(2);
    last["closed"] = Value::boolean(false);
    auto probe = [&]() -> Snapshot {
      Snapshot current;
      current["active"] = Value::i64(tick >= 3 ? 0 : 2);
      current["closed"] = Value::boolean(tick >= 3);
      ++tick;
      return current;
    };
    auto report = observe_quiescence(probe, expected, PollOptions{2000, 1});
    CHECK(report.settled);
    CHECK(report.pending.empty());
    CHECK(report.samples.size() >= 4);
    CHECK(report.last["closed"].has_value());
    CHECK_EQ(report.last["closed"]->as_bool(), std::optional<bool>(true));
  }
  {
    Snapshot expected;
    expected["still_running"] = Value::boolean(false);
    auto probe = []() -> Snapshot {
      Snapshot current;
      current["still_running"] = Value::boolean(true);
      return current;
    };
    bool threw = false;
    try {
      assert_quiescent(probe, expected, PollOptions{60, 5});
    } catch (const std::runtime_error& error) {
      threw = true;
      CHECK(std::string(error.what()).find("QUIESCENCE_TIMEOUT") !=
            std::string::npos);
      CHECK(std::string(error.what()).find("still_running") !=
            std::string::npos);
    }
    CHECK(threw);
  }

  // Residue: keys must return to their pre-dispose values.
  {
    int remaining = 0;
    Snapshot before;
    before["handles"] = Value::i64(1);
    auto after = [&]() -> Snapshot {
      Snapshot current;
      current["handles"] = Value::i64(remaining);
      return current;
    };
    bool threw = false;
    try {
      assert_no_residue(before, after, {"handles"}, PollOptions{40, 5});
    } catch (const std::runtime_error& error) {
      threw = true;
      CHECK(std::string(error.what()).find("RESIDUE_DETECTED") !=
            std::string::npos);
    }
    CHECK(threw);
  }
  {
    int remaining = 1;
    std::thread reducer([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      remaining = 0;
    });
    Snapshot before;
    before["handles"] = Value::i64(1);
    auto settled = assert_no_residue(
        before,
        [&]() -> Snapshot {
          Snapshot current;
          current["handles"] = Value::i64(remaining);
          return current;
        },
        {"handles"}, PollOptions{2000, 2});
    reducer.join();
    CHECK_EQ(settled["handles"]->as_i64(), std::optional<std::int64_t>(1));
  }

  // DisposeObserver exactly-once assertions.
  {
    DisposeObserver observer;
    observer.invoke_once([] {});
    observer.assert_once();
    bool threw = false;
    try {
      DisposeObserver twice;
      auto wrapped = twice.wrap([] {});
      wrapped();
      wrapped();
      twice.assert_once();
    } catch (const std::runtime_error& error) {
      threw = true;
      CHECK(std::string(error.what()).find("DISPOSE_CALL_COUNT") !=
            std::string::npos);
    }
    CHECK(threw);
    bool failed = false;
    try {
      DisposeObserver broken;
      broken.invoke_once([] { throw std::runtime_error("nope"); });
    } catch (const std::runtime_error& error) {
      failed = true;
      CHECK(std::string(error.what()).find("DISPOSE_FAILED") !=
            std::string::npos);
    }
    CHECK(failed);
  }

  return zftest::finish();
}
