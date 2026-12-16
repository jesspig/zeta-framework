#include "zeta/framework/object_link.hpp"

#include <atomic>
#include <future>
#include <thread>

#include "test_framework.hpp"
using namespace zeta::framework::objects;
using zeta::runtime::Value;
using namespace std::chrono_literals;
int main() {
  auto codec = json_codec();
  auto raw = codec.encode({1, 2, 3, "data", Value::i64(1)});
  CHECK(codec.decode(raw).seq == 2);
  for (auto invalid : {"bad", "{}"}) {
    bool rejected = false;
    try {
      codec.decode(invalid);
    } catch (...) {
      rejected = true;
    }
    CHECK(rejected);
  }
  for (auto make : {memory_link_pair, ipc_link_pair, ws_link_pair}) {
    auto [a, b] = make({.generation = 5, .max_queue = 3});
    std::promise<void> drained, closed;
    std::vector<Value> seen;
    std::mutex mutex;
    b.on_message([&](Value v) {
      std::lock_guard l(mutex);
      seen.push_back(v);
    });
    a.pause();
    for (int i = 1; i <= 3; ++i) a.send(Value::i64(i));
    CHECK(a.queued() == 3);
    bool full = false;
    try {
      a.send({});
    } catch (const BackpressureError&) {
      full = true;
    }
    CHECK(full);
    auto stop = a.on_drain([&] { drained.set_value(); });
    a.resume();
    CHECK(drained.get_future().wait_for(2s) == std::future_status::ready);
    stop();
    auto receipt = a.send_with_receipt(Value::string("last")).get();
    CHECK(receipt.ok && receipt.generation == 5);
    b.ingest(raw);
    b.ingest("bad");
    {
      std::lock_guard l(mutex);
      CHECK(seen.size() == 4 && seen.front() == Value::i64(1) &&
            seen.back() == Value::string("last"));
    }
    std::promise<Value> reverse;
    a.on_message([&](Value v) { reverse.set_value(v); });
    CHECK(b.send_with_receipt(Value::i64(6)).get().ok);
    CHECK(reverse.get_future().get() == Value::i64(6));
    a.pause();
    auto late = a.send_with_receipt({}, 5ms);
    bool timeout = false;
    try {
      late.get();
    } catch (const std::exception& e) {
      timeout = std::string(e.what()) == "RECEIPT_TIMEOUT";
    }
    CHECK(timeout && a.pending_receipts() == 0);
    a.on_close([&] { closed.set_value(); });
    auto pending = a.send_with_receipt({});
    b.close();
    bool rejected = false;
    try {
      pending.get();
    } catch (const PeerClosedError&) {
      rejected = true;
    }
    CHECK(rejected);
    CHECK(closed.get_future().wait_for(2s) == std::future_status::ready &&
          a.closed());
    a.send({});
  }
  auto [old_a, old_b] = ipc_link_pair();
  old_a.pause();
  auto stale = old_a.send_with_receipt({});
  old_a.close();
  old_b.close();
  bool lost = false;
  try {
    stale.get();
  } catch (const PeerClosedError&) {
    lost = true;
  }
  CHECK(lost);
  auto [new_a, new_b] = ipc_link_pair({.generation = 2});
  std::string payload(70000, 'p');
  std::promise<Value> delivered;
  new_b.on_message([&](Value v) { delivered.set_value(v); });
  CHECK(new_a.send_with_receipt(Value::string(payload)).get().generation == 2);
  CHECK(delivered.get_future().get() == Value::string(payload));
  new_a.close();
  return zftest::finish();
}
