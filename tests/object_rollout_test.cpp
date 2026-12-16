#include "zeta/framework/object_rollout.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "test_framework.hpp"
using namespace zeta::framework::objects;
using zeta::runtime::Value;
using namespace std::chrono_literals;
int main() {
  Rollout r({"a", "b"});
  CHECK(r.generation() == 1);
  CHECK(r.begin_canary({"a"}, 2).canary.size() == 1);
  CHECK(r.route("a", 2) && !r.route("a", 1) && r.route("b", 1) &&
        !r.route("b", 2));
  CHECK(r.promote().promoted == std::vector<std::string>{"b"});
  auto work = r.acquire_work("b");
  CHECK(r.rollback().rolled_back.size() == 2);
  CHECK(!r.route("a", 1) && r.generation() == 1 && r.hosts()[1].draining);
  auto drain = std::async(std::launch::async, [&] { return r.drain(); });
  CHECK(drain.wait_for(5ms) == std::future_status::timeout);
  work.release();
  work.release();
  CHECK(drain.get().size() == 2);
  CHECK(r.route("b", 1) && r.phase() == "stable");
  r.close();
  CHECK(!r.route("b", 1));
  return zftest::finish();
}
