#include "zeta/framework/object_host.hpp"

#include <algorithm>

#include "test_framework.hpp"
using namespace zeta::framework::objects;
using zeta::runtime::Value;
using namespace std::chrono_literals;
int main() {
  auto empty = Value::object({});
  auto c = define_contract({"example.main", "1", empty, empty});
  Principal p{"u", "s", make_realm("tenant")};
  Admission call{p, grant_for(p, {c.name()})};
  int calls = 0;
  Host host;
  auto report = host.load(
      {{"main", [&](FacetHost& h) {
          h.serve(c, [&](const Value&, const Self&, const Admission&) {
            ++calls;
            return Product{42};
          });
        }}});
  CHECK(report.loaded == std::vector<std::string>{"main"});
  auto missing = host.get(c, empty, {p});
  missing.ready().wait();
  CHECK(missing.state() == "denied" && missing.reason() == "MISSING_GRANT" &&
        !missing.value().has_value());
  auto wrong = call;
  wrong.grant->realm = make_realm("tenant");
  CHECK(host.get(c, empty, wrong).reason() == "REALM_MISMATCH");
  CHECK(host.get(c, empty, {p, grant_for(p, {})}).reason() ==
        "RESOURCE_FORBIDDEN");
  CHECK(calls == 0 && host.references(c).empty());
  CHECK(decide_admission({}).reason == "MISSING_PRINCIPAL");
  auto restricted = call;
  restricted.grant->actions = Strings{"get"};
  restricted.action = "write";
  CHECK(host.route(c, restricted).reason == "ACTION_FORBIDDEN");
  restricted.action = "get";
  restricted.grant->origins =
      Origins{{.kind = "remote", .method = "POST", .path_segments = {"api"}}};
  restricted.origin = Origin{
      .kind = "remote", .method = "post", .path_segments = {"api", "v1"}};
  CHECK(host.route(c, restricted).allowed());
  restricted.origin->path_segments = {"other"};
  CHECK(host.route(c, restricted).reason == "ORIGIN_FORBIDDEN");
  restricted.revoked = std::set<std::string>{restricted.grant->id};
  CHECK(host.route(c, restricted).reason == "GRANT_REVOKED");
  restricted.grant->principal.user_id = "mismatch";
  CHECK(host.route(c, restricted).reason == "PRINCIPAL_MISMATCH");
  CHECK(decide_admission(call, [](const Admission&) {
          return Decision{"ORIGIN_FORBIDDEN"};
        }).reason == "ORIGIN_FORBIDDEN");
  CHECK(classify_object_error(missing.error()) == "ADMISSION");
  Host locked;
  locked.serve(c, [](auto&, auto&, auto&) { return Product{true}; },
               {.realm = p.realm});
  Principal other{"u", "s", make_realm("tenant")};
  CHECK(locked.get(c, empty, {other, grant_for(other, {"*"})}).reason() ==
        "REALM_MISMATCH");
  locked.get(c, empty, call).ready().wait();
  CHECK(locked.references(c).size() == 1);
  auto retained = locked.references(c);
  if (!retained.empty()) retained.front().release();
  CHECK(locked.references(c).empty());
  locked.close();
  CHECK(locked.get(c, empty, call).reason() == "HOST_CLOSED");
  auto first = host.get(c, empty, call);
  first.ready().wait();
  auto held = host.hold(c, empty, call);
  CHECK(first.state() == "live" && std::any_cast<int>(held.value()) == 42);
  CHECK(host.references(c).size() == 2 && calls == 1);
  held.release();
  held.release();
  CHECK(held.released() && held.state() == "ended" &&
        !held.value().has_value());
  first.release();
  CHECK(host.references(c).empty());
  std::promise<void> gate;
  auto wait = gate.get_future().share();
  std::atomic<int> count = 0;
  auto dep = define_contract({"example.dep", "1", empty, empty});
  Host parked;
  auto both = Admission{p, grant_for(p, {"*"})};
  parked.serve(c,
               [&](auto&, auto&, auto&) {
                 ++count;
                 wait.wait();
                 return Product{true};
               },
               {.dependencies = {dep}});
  References refs;
  for (int i = 0; i < 5; ++i) refs.push_back(parked.get(c, empty, both));
  for (auto& r : refs)
    CHECK(r.state() == "loading" && r.reason() == "PARKED:example.dep" &&
          r.generation() == refs.front().generation());
  parked.serve(dep, [](auto&, auto&, auto&) { return Product{1}; });
  parked.get(dep, empty, both).ready().wait();
  gate.set_value();
  for (auto& r : refs) {
    r.ready().wait();
    CHECK(r.state() == "live");
  }
  CHECK(count == 1);
  parked.close();
  CHECK(refs.front().state() == "ended");
  std::promise<void> entered, go;
  int disposed = 0;
  bool broken = true;
  Host live({.drain_timeout = 30ms});
  using Greet = std::function<std::string(std::string)>;
  auto facet = [&](std::string v) {
    return Facet{"g", [&, v](FacetHost& h) {
                   h.serve(c,
                           [&, v](auto&, auto&, auto&) {
                             if (v == "v2") {
                               entered.set_value();
                               go.get_future().wait();
                             }
                             if (v == "bad" && broken)
                               throw std::runtime_error("broken");
                             return Product{Greet([v](auto name) {
                                              return v + ":" + name;
                                            }),
                                            [&] { ++disposed; }};
                           },
                           {.digest = v});
                 }};
  };
  live.load({facet("v1")});
  auto old = live.get(c, empty, call);
  old.ready().wait();
  auto invoke = [](const Reference& r) {
    return std::any_cast<Greet>(r.value())("x");
  };
  CHECK(invoke(old) == "v1:x");
  auto updating = std::async(std::launch::async,
                             [&] { return live.reload({facet("v2")}); });
  entered.get_future().wait();
  auto timed = live.get(c, empty, call);
  CHECK(timed.reason() == "TIMEOUT" &&
        classify_object_error(timed.error()) == "TIMEOUT");
  auto pending =
      std::async(std::launch::async, [&] { return live.get(c, empty, call); });
  CHECK(pending.wait_for(2ms) == std::future_status::timeout);
  go.set_value();
  CHECK(updating.get().restarted.size() == 1);
  auto fresh = pending.get();
  CHECK(fresh.generation() > old.generation() && invoke(fresh) == "v2:x" &&
        invoke(old) == "v1:x");
  CHECK(disposed == 0);
  old.release();
  CHECK(disposed == 1);
  CHECK(live.reload({facet("bad")}).failed.size() == 1);
  CHECK(invoke(live.get(c, empty, call)) == "v2:x");
  broken = false;
  CHECK(live.reload().restarted.size() == 1);
  CHECK(invoke(live.get(c, empty, call)) == "bad:x");
  CHECK(live.reload({}).ended.size() == 1);
  CHECK(live.references(c).empty());
  broken = true;
  Host retry;
  retry.load({facet("bad")});
  auto failed = retry.get(c, empty, call);
  failed.ready().wait();
  CHECK(failed.state() == "failed" &&
        classify_object_error(failed.error()) == "FACTORY");
  broken = false;
  CHECK(retry.reload().retried.size() == 1);
  CHECK(retry.get(c, empty, call).state() == "live");
  auto events = live.telemetry()->events();
  CHECK(std::ranges::any_of(
      events, [](auto& e) { return e.kind == "restart" && e.ts > 0; }));
  live.close();
  retry.close();
  return zftest::finish();
}
