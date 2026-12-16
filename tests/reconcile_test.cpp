#include "test_framework.hpp"
#include <atomic>
#include <thread>

#include "zeta/framework/reconcile.hpp"

using namespace zeta::framework;

namespace {

Contribution svc(const std::string& name, const std::string& iface) {
  Contribution c;
  c.kind = ContributionKind::Service;
  c.name = name;
  c.payload = Value::object({{"interface", Value::string(iface)}});
  return c;
}

Contribution resource(const std::string& name, const std::string& category,
                      const std::string& content) {
  Contribution c;
  c.kind = ContributionKind::Resource;
  c.name = name;
  c.payload = Value::object({{"category", Value::string(category)},
                             {"content", Value::string(content)}});
  return c;
}

ComponentSpec plain(const std::string& id, std::vector<Contribution> contributions) {
  ComponentSpec spec;
  spec.id = id;
  spec.contributions = std::move(contributions);
  return spec;
}

std::string fiber_of(Reconciler& rec, const std::string& id) {
  auto record = rec.component(id);
  if (!record || !record->fiber_id.has_value()) return "none";
  return *record->fiber_id;
}

}  // namespace

int main() {
  // Eligibility is the conjunction of the three registration gates.
  {
    auto ok = evaluate_eligibility(EligibilityInput{true, true, true});
    CHECK(ok.eligible);
    CHECK(ok.reason.empty());
    auto bad_manifest = evaluate_eligibility(EligibilityInput{false, true, true});
    CHECK(!bad_manifest.eligible);
    CHECK(bad_manifest.reason.find("manifest") != std::string::npos);
    auto bad_digest = evaluate_eligibility(EligibilityInput{true, false, true});
    CHECK(!bad_digest.eligible);
    CHECK(bad_digest.reason.find("digest") != std::string::npos);
    auto bad_level = evaluate_eligibility(EligibilityInput{true, true, false});
    CHECK(!bad_level.eligible);
    CHECK(bad_level.reason.find("level") != std::string::npos);
  }

  // Activation semantics: contributions land only while the fiber is
  // active, driven purely by coeffects (DR-01/DR-03).
  {
    zeta::runtime::Runtime runtime;
    ContributionRegistry contributions;
    ResourceRegistry resources;
    Reconciler rec(runtime, contributions, resources);
    auto spec = plain("comp.a", {svc("a.svc", "a.if"),
                                 resource("a-skill", "skills", "A")});
    spec.coeffect_requirements.push_back(
        Requirement::present("feature.a"));
    CHECK(rec.define_component(spec).ok);
    CHECK(rec.start_component("comp.a").ok);
    CHECK(rec.is_installed("comp.a"));
    CHECK(!rec.is_running("comp.a"));
    CHECK(!contributions.find(ContributionKind::Service, "a.svc").has_value());
    CHECK(!resources.find("skills", "a-skill").has_value());

    rec.set_coeffect("feature.a", Value::boolean(true));
    CHECK(rec.is_running("comp.a"));
    CHECK(contributions.find(ContributionKind::Service, "a.svc").has_value());
    auto res = resources.find("skills", "a-skill");
    CHECK(res.has_value());
    if (res) CHECK_EQ(*res, std::string("A"));

    CHECK(rec.erase_coeffect("feature.a"));
    CHECK(!rec.is_running("comp.a"));
    CHECK(!contributions.find(ContributionKind::Service, "a.svc").has_value());
    CHECK(!resources.find("skills", "a-skill").has_value());
    CHECK(rec.is_installed("comp.a"));
  }

  // Reconcile diff: only the difference starts/stops; a failing start
  // aborts the plan with the previous set untouched.
  {
    zeta::runtime::Runtime runtime;
    ContributionRegistry contributions;
    ResourceRegistry resources;
    Reconciler rec(runtime, contributions, resources);
    CHECK(rec.define_component(plain("a", {svc("a.svc", "a.if")})).ok);
    CHECK(rec.define_component(plain("b", {svc("b.svc", "b.if")})).ok);
    auto bad = plain("bad", {svc("bad.svc", "bad.if")});
    bad.fail_on_install = true;
    CHECK(rec.define_component(bad).ok);
    CHECK(rec.start_component("a").ok);
    CHECK(rec.start_component("b").ok);
    const std::string b_fiber = fiber_of(rec, "b");

    const std::vector<std::string> desired_bc = {"b", "bad"};
    auto plan = rec.plan(desired_bc);
    const std::vector<std::string> expect_start = {"bad"};
    const std::vector<std::string> expect_stop = {"a"};
    const std::vector<std::string> expect_same = {"b"};
    CHECK(plan.to_start == expect_start);
    CHECK(plan.to_stop == expect_stop);
    CHECK(plan.unchanged == expect_same);

    auto failed = rec.reconcile(desired_bc);
    CHECK(!failed.ok);
    CHECK_EQ(failed.code, std::string("E-RELOAD-01"));
    CHECK(rec.is_installed("a"));
    CHECK(rec.is_running("a"));
    CHECK(rec.is_installed("b"));
    CHECK_EQ(fiber_of(rec, "b"), b_fiber);
    CHECK(!rec.is_installed("bad"));
    CHECK(contributions.find(ContributionKind::Service, "a.svc").has_value());
    CHECK(contributions.find(ContributionKind::Service, "b.svc").has_value());
    CHECK(!contributions.find(ContributionKind::Service, "bad.svc").has_value());

    const std::vector<std::string> desired_b = {"b"};
    auto applied = rec.reconcile(desired_b);
    CHECK(applied.ok);
    CHECK(!rec.is_installed("a"));
    CHECK(!contributions.find(ContributionKind::Service, "a.svc").has_value());
    CHECK_EQ(fiber_of(rec, "b"), b_fiber);

    // Empty plan is a no-op success.
    CHECK(rec.reconcile(desired_b).ok);
    CHECK_EQ(fiber_of(rec, "b"), b_fiber);
  }

  // Only changed components acquire fresh fibers.
  {
    zeta::runtime::Runtime runtime;
    ContributionRegistry contributions;
    ResourceRegistry resources;
    Reconciler rec(runtime, contributions, resources);
    auto x_old = plain("x", {svc("x.old", "x.old.if")});
    x_old.coeffect_requirements.push_back(
        Requirement::present("feature.x"));
    auto y_spec = plain("y", {svc("y.svc", "y.if"),
                              resource("y-theme", "themes", "dark")});
    CHECK(rec.define_component(x_old).ok);
    CHECK(rec.define_component(y_spec).ok);
    rec.set_coeffect("feature.x", Value::boolean(true));
    CHECK(rec.start_component("x").ok);
    CHECK(rec.start_component("y").ok);
    CHECK(rec.is_running("x"));
    const std::string x_fiber_before = fiber_of(rec, "x");
    const std::string y_fiber_before = fiber_of(rec, "y");

    auto x_new = plain("x", {svc("x.new", "x.new.if")});
    x_new.coeffect_requirements.push_back(
        Requirement::present("feature.x"));
    const std::vector<std::pair<std::string, ComponentSpec>> new_specs = {
        {"x", x_new}, {"y", y_spec}};
    auto outcome = rec.reload_all(new_specs);
    CHECK(outcome.ok);
    CHECK(outcome.reloaded == std::vector<std::string>{"x"});
    CHECK(outcome.downgraded.empty());
    CHECK(fiber_of(rec, "x") != x_fiber_before);
    CHECK_EQ(fiber_of(rec, "y"), y_fiber_before);
    CHECK(!contributions.find(ContributionKind::Service, "x.old").has_value());
    CHECK(contributions.find(ContributionKind::Service, "x.new").has_value());
    CHECK(contributions.find(ContributionKind::Service, "y.svc").has_value());
    auto theme = resources.find("themes", "y-theme");
    CHECK(theme.has_value());
    if (theme) CHECK_EQ(*theme, std::string("dark"));
    CHECK(rec.is_running("x"));
  }

  // Transactional reload, mid-failure: whole group rolls back to the
  // snapshot and the old version keeps serving (scenario output in
  // the failure message asserted below).
  {
    zeta::runtime::Runtime runtime;
    ContributionRegistry contributions;
    ResourceRegistry resources;
    Reconciler rec(runtime, contributions, resources);
    auto x_old = plain("x", {svc("x.old", "x.old.if"),
                             resource("x-res", "prompts", "old prompt")});
    x_old.coeffect_requirements.push_back(
        Requirement::present("feature.x"));
    auto y_old = plain("y", {svc("y.svc", "y.if")});
    CHECK(rec.define_component(x_old).ok);
    CHECK(rec.define_component(y_old).ok);
    rec.set_coeffect("feature.x", Value::boolean(true));
    CHECK(rec.start_component("x").ok);
    CHECK(rec.start_component("y").ok);
    const std::string x_fiber_before = fiber_of(rec, "x");
    const std::vector<Contribution> before = contributions.list();
    CHECK_EQ(before.size(), std::size_t{3});

    auto x_new = plain("x", {svc("x.new", "x.new.if")});
    x_new.coeffect_requirements.push_back(
        Requirement::present("feature.x"));
    auto y_broken = plain("y", {svc("y.new", "y.new.if")});
    y_broken.fail_on_install = true;
    const std::vector<std::pair<std::string, ComponentSpec>> new_specs = {
        {"x", x_new}, {"y", y_broken}};
    auto outcome = rec.reload_all(new_specs);
    CHECK(!outcome.ok);
    CHECK_EQ(outcome.code, std::string("E-RELOAD-01"));
    CHECK(outcome.message.find("rolled back") != std::string::npos);
    CHECK(outcome.message.find("snapshot restored") != std::string::npos);
    std::cout << "reload-rollback scenario: " << outcome.message << "\n";

    const std::vector<Contribution> after = contributions.list();
    CHECK(after == before);
    CHECK_EQ(fiber_of(rec, "x"), x_fiber_before);
    CHECK_EQ(after.front().generation, before.front().generation);
    CHECK(rec.is_running("x"));
    CHECK(rec.is_running("y"));
    CHECK(!contributions.find(ContributionKind::Service, "x.new").has_value());
    auto prompt = resources.find("prompts", "x-res");
    CHECK(prompt.has_value());
    if (prompt) CHECK_EQ(*prompt, std::string("old prompt"));
  }

  // Eligibility downgrade: ineligible components are skipped by
  // reload untouched, eligible siblings still reload.
  {
    zeta::runtime::Runtime runtime;
    ContributionRegistry contributions;
    ResourceRegistry resources;
    Reconciler rec(runtime, contributions, resources);
    auto d_spec = plain("d", {svc("d.svc", "d.if")});
    d_spec.eligibility.digest_ok = false;
    CHECK(rec.define_component(d_spec).ok);
    auto d_record = rec.component("d");
    CHECK(d_record.has_value());
    if (d_record) {
      CHECK(!d_record->eligible_for_reload);
      CHECK(d_record->downgrade_reason.find("digest") != std::string::npos);
    }
    CHECK(rec.define_component(plain("e", {svc("e.svc", "e.if")})).ok);
    CHECK(rec.start_component("d").ok);
    CHECK(rec.start_component("e").ok);
    const std::string d_fiber = fiber_of(rec, "d");
    const std::string e_fiber = fiber_of(rec, "e");

    const std::vector<std::pair<std::string, ComponentSpec>> new_specs = {
        {"d", plain("d", {svc("d.new", "d.new.if")})},
        {"e", plain("e", {svc("e.new", "e.new.if")})}};
    auto outcome = rec.reload_all(new_specs);
    CHECK(outcome.ok);
    const std::vector<std::string> expect_downgraded = {"d"};
    const std::vector<std::string> expect_reloaded = {"e"};
    CHECK(outcome.downgraded == expect_downgraded);
    CHECK(outcome.reloaded == expect_reloaded);
    CHECK_EQ(fiber_of(rec, "d"), d_fiber);
    CHECK(fiber_of(rec, "e") != e_fiber);
    CHECK(contributions.find(ContributionKind::Service, "d.svc").has_value());
    CHECK(!contributions.find(ContributionKind::Service, "d.new").has_value());
    CHECK(contributions.find(ContributionKind::Service, "e.new").has_value());
  }

  // Definition and lookup errors.
  {
    zeta::runtime::Runtime runtime;
    ContributionRegistry contributions;
    ResourceRegistry resources;
    Reconciler rec(runtime, contributions, resources);
    Contribution invalid;
    invalid.kind = ContributionKind::Service;
    invalid.name = "invalid.svc";
    invalid.payload = Value::object({});
    auto bad_spec = plain("baddef", {invalid});
    auto defined = rec.define_component(bad_spec);
    CHECK(!defined.ok);
    CHECK_EQ(defined.code, std::string("E-REG-01"));
    CHECK(!rec.start_component("missing").ok);
    CHECK(!rec.stop_component("missing").ok);
    CHECK(!rec.component("missing").has_value());
    CHECK(rec.define_component(plain("ok", {svc("ok.svc", "ok.if")})).ok);
    {
      auto duplicate = rec.define_component(plain("ok", {svc("ok.other", "ok.other.if")}));
      CHECK(!duplicate.ok);
      CHECK_EQ(duplicate.code, std::string("E-RELOAD-01"));
      CHECK(duplicate.message.find("duplicate") != std::string::npos);
    }
    CHECK(rec.stop_component("ok").ok);
    CHECK(rec.start_component("ok").ok);
    CHECK(rec.start_component("ok").ok);
    CHECK(rec.stop_component("ok").ok);
    CHECK(rec.stop_component("ok").ok);
  }

  {
    zeta::runtime::Runtime runtime;
    ContributionRegistry contributions;
    ResourceRegistry resources;
    Reconciler rec(runtime, contributions, resources);
    auto mixed = rec.define_component(plain("mixed", {svc("", "invalid"), svc("good", "ok")}));
    CHECK(mixed.ok);
    CHECK_EQ(mixed.code, std::string("E-REG-01"));
    CHECK(rec.start_component("mixed").ok);
    CHECK_EQ(contributions.size(), std::size_t{1});
    CHECK(contributions.find(ContributionKind::Service, "good").has_value());
  }
  {
    zeta::runtime::Runtime runtime;
    ContributionRegistry contributions;
    ResourceRegistry resources;
    Reconciler rec(runtime, contributions, resources);
    auto make = [](std::string text) {
      return plain("theme", {resource("style", "themes", text)});
    };
    CHECK(rec.define_component(make("old")).ok);
    CHECK(rec.start_component("theme").ok);
    std::atomic<bool> hole = false, started = false;
    std::jthread reader([&](std::stop_token token) {
      do {
        if (!resources.find("themes", "style") ||
            !contributions.find(ContributionKind::Resource, "style")) hole = true;
        started = true;
      } while (!token.stop_requested());
    });
    while (!started) std::this_thread::yield();
    for (int i = 0; i < 20; ++i) {
      auto text = std::to_string(i);
      CHECK(rec.reload_all({{"theme", make(text)}}).ok);
      CHECK_EQ(resources.find("themes", "style"), text);
    }
    reader.request_stop();
    reader.join();
    CHECK(!hole);
    auto low = plain("low", {});
    low.eligibility.level_ok = false;
    CHECK(rec.reload_all({{"low", low}, {"theme", make("19")}}).downgraded ==
          std::vector<std::string>{"low"});
    CHECK(!rec.is_installed("low"));
    CHECK(rec.stop_component("theme").ok);
    CHECK(resources.empty() && contributions.empty());
  }
  {
    zeta::runtime::Runtime runtime;
    ContributionRegistry contributions;
    ResourceRegistry resources;
    Reconciler rec(runtime, contributions, resources);
    for (std::string id : {"a", "b", "c", "d"}) {
      CHECK(rec.define_component(plain(id, {svc(id, "v1")})).ok);
    }
    CHECK(rec.reconcile({"a", "b", "c"}).ok);
    auto before = rec.started_ids();
    auto parent = runtime.fiber(fiber_of(rec, "b"));
    zeta::runtime::FiberSpec child;
    child.uid = "fault.child";
    child.parent = parent.get();
    child.realm = parent->realm();
    child.apply = [](auto&, auto&) {
      return zeta::runtime::Effect::disposer([] {
        return zeta::runtime::make_effect_error("stop fault");
      });
    };
    auto fault = runtime.create(child);
    CHECK(fault.fiber && !fault.fiber->refresh());
    auto result = rec.reconcile({"a", "d"});
    CHECK(!result.ok);
    CHECK_EQ(rec.started_ids(), before);
    CHECK(rec.is_running("b") && rec.is_running("c"));
    CHECK(!rec.is_installed("d"));
    CHECK_EQ(contributions.size(), std::size_t{3});
    child.uid = "fault.reload";
    auto restored = runtime.fiber(fiber_of(rec, "b"));
    child.parent = restored.get();
    auto reload_fault = runtime.create(child);
    CHECK(reload_fault.fiber && !reload_fault.fiber->refresh());
    auto snapshot = contributions.list();
    auto reload = rec.reload_all({{"b", plain("b", {svc("b", "v2")})}});
    CHECK(!reload.ok && reload.reloaded.empty());
    CHECK_EQ(rec.started_ids(), before);
    CHECK_EQ(contributions.list(), snapshot);
  }
  return zftest::finish();
}