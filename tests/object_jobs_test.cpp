#include "zeta/framework/object_jobs.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "test_framework.hpp"
using namespace zeta::framework::objects;
using zeta::runtime::Value;
using namespace std::chrono_literals;
int main() {
  std::promise<void> entered, resume;
  JobRunner runner([&](const Value& payload, JobContext ctx) {
    if (ctx.attempt == 1) {
      entered.set_value();
      resume.get_future().wait();
      return Value::string("stale");
    }
    return payload;
  });
  auto first = runner.enqueue("k", Value::string("ok"));
  CHECK(first == runner.enqueue("k", {}));
  CHECK(runner.pending() == 1);
  auto run = std::async(std::launch::async, [&] { runner.run(); });
  entered.get_future().wait();
  CHECK(runner.active() == 1 && runner.status("k") == "running");
  runner.crash();
  CHECK(runner.status("k") == "queued");
  runner.run();
  resume.set_value();
  run.get();
  runner.run();
  CHECK(runner.record("k")->result == Value::string("ok") &&
        runner.record("k")->attempts == 2 && runner.active() == 0);
  runner.close();
  JobRunner bad([](auto&, auto) -> Value { throw std::runtime_error("bad"); },
                1, 2);
  bad.enqueue("x", {});
  bad.run();
  bad.run();
  CHECK(bad.status("x") == "failed");
  auto store = open_sqlite_store({"watch.db"});
  auto a = open_document(*store, define_document({"a", Value::i64(1)}));
  auto b = open_document(*store, define_document({"b", Value::i64(2)}));
  store->commit(a.table(), Value::i64(1));
  store->commit(b.table(), Value::i64(2));
  std::atomic<int> notifications = 0, changes = 0;
  auto watch =
      native_watch(*store, a, [&](Value, std::uint64_t) { ++changes; });
  auto derived =
      derive(*store, a, [](Value v) { return Value::i64(*v.as_i64() * 2); });
  auto q = live_query(
      *store, {a, b},
      [&] {
        return Value::i64(*store->read(a.table()).as_i64() +
                          *store->read(b.table()).as_i64());
      },
      [&](Value) { ++notifications; });
  CHECK(derived.value() == Value::i64(2) && q.value() == Value::i64(3));
  auto wait_for = [&](auto done) {
    for (int i = 0; i < 500 && !done(); ++i) std::this_thread::sleep_for(2ms);
    CHECK(done());
  };
  store->commit(a.table(), Value::i64(3));
  wait_for([&] {
    return derived.value() == Value::i64(6) && q.value() == Value::i64(5) &&
           changes == 1 && notifications == 1;
  });
  watch.stop();
  derived.stop();
  store->commit(b.table(), Value::i64(3));
  wait_for([&] { return q.value() == Value::i64(6) && notifications == 2; });
  store->commit(a.table(), Value::i64(3));
  std::this_thread::sleep_for(20ms);
  q.stop();
  CHECK(notifications == 2 && changes == 1);
  store->close();
  return zftest::finish();
}
