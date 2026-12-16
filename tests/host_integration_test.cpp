#include "test_framework.hpp"
#include "test_util.hpp"

#include "zeta/framework/host.hpp"

using namespace zeta::framework;

namespace {

Contribution svc(const std::string& name, const std::string& iface) {
  Contribution c;
  c.kind = ContributionKind::Service;
  c.name = name;
  c.payload = Value::object({{"interface", Value::string(iface)}});
  return c;
}

}  // namespace

int main() {
  const std::vector<std::string> tags = {"windows", "x64"};
  FrameworkHost host(tags);

  // Component activation flows through the shared registries: what
  // the reconciler registers is exactly what the host exposes.
  ComponentSpec spec;
  spec.id = "host.comp";
  spec.contributions = {svc("host.svc", "host.if")};
  Contribution skill;
  skill.kind = ContributionKind::Resource;
  skill.name = "host-skill";
  skill.payload = Value::object({{"category", Value::string("skills")},
                                 {"content", Value::string("host body")}});
  spec.contributions.push_back(skill);
  spec.coeffect_requirements.push_back(
      Requirement::equals("host.enabled", Value::boolean(true)));
  CHECK(host.reconciler().define_component(spec).ok);
  CHECK(host.reconciler().start_component("host.comp").ok);
  CHECK(!host.reconciler().is_running("host.comp"));
  host.reconciler().set_coeffect("host.enabled", Value::boolean(false));
  CHECK(!host.reconciler().is_running("host.comp"));
  host.reconciler().set_coeffect("host.enabled", Value::boolean(true));
  CHECK(host.reconciler().is_running("host.comp"));
  CHECK(host.contributions().find(ContributionKind::Service, "host.svc").has_value());
  auto skill_body = host.resources().find("skills", "host-skill");
  CHECK(skill_body.has_value());
  if (skill_body) CHECK_EQ(*skill_body, std::string("host body"));

  // Direct runtime coeffect changes are reflected on read (DR-01:
  // activation follows coeffects, not init levels).
  auto fiber = host.runtime().fiber(*host.reconciler().component("host.comp")->fiber_id);
  auto binding = host.runtime().active_binding(fiber->spec().inject.front(), fiber->realm());
  CHECK(binding != nullptr);
  host.runtime().release(binding);
  CHECK(!host.reconciler().is_running("host.comp"));
  CHECK(!host.contributions().find(ContributionKind::Service, "host.svc").has_value());
  host.reconciler().set_coeffect("host.enabled", Value::boolean(true));
  CHECK(host.reconciler().is_running("host.comp"));

  // Host-created contexts restore local values on disposal.
  {
    auto host_ctx = host.make_context("host-realm");
    auto key = host_ctx.define_key("host.value");
    auto binding = host_ctx.set(key, Value::i64(9));
    CHECK(!binding.disposed());
    CHECK_EQ(host_ctx.get(key)->as_i64(), std::optional<std::int64_t>(9));
    binding.dispose();
    CHECK(!host_ctx.has(key));
  }
  // Observability facade records host-level events.
  int events = 0;
  host.observability().subscribe("host.ready", [&](const std::string&, const Value&) {
    ++events;
  });
  host.observability().emit_event("host.ready", Value::object({}));
  CHECK_EQ(events, 1);
  // emit_event itself writes no log record (F-02); logging is explicit.
  CHECK_EQ(host.observability().log_count(), std::size_t{0});
  host.observability().info("host", "ready");
  CHECK(host.observability().log_count() >= 1);

  // Store round-trip through the host factory.
  {
    auto opened = host.open_document_store(StoreOptions{":memory:", kStoreSchemaCurrent});
    CHECK(opened.ok());
    if (opened.ok()) {
      Contract contract("note", kStoreSchemaCurrent);
      contract.field("title", FieldType::String, true);
      Document doc = Document::make(
          contract, Value::object({{"title", Value::string("host doc")}}));
      CHECK(opened.store->put("doc1", doc).ok());
      auto got = opened.store->get("doc1");
      CHECK(got.found());
      if (got.found()) CHECK(*got.document == doc);
    }
  }

  // Extension loading through the host loader merges into the same
  // contribution registry the reconciler uses.
  {
    const auto dir = zftest_util::fresh_dir("zeta-framework-host-plugin");
    const std::string file_name = zftest_util::copy_plugin(SAMPLE_PLUGIN_PATH, dir);
    const std::string digest = zftest_util::sha256_of_file(dir / file_name);
    zftest_util::write_manifest(dir, "ext.sample", file_name, digest);
    ExtensionReviewConfig trusted;
    trusted.trusted = true;
    host.loader().set_review_policy(trusted);
    host.loader().register_manifest_file((dir / "manifest.json").string());
    auto outcome = host.loader().load_in_process("ext.sample");
    CHECK(outcome.ok);
    ComponentSpec bound;
    bound.id = "ext.sample";
    CHECK(host.reconciler().define_component(bound).ok);
    CHECK(!host.reconciler().component(bound.id)->eligible_for_reload);
    CHECK(host.loader().raise_init_level(InitLevel::Full));
    CHECK(host.contributions().find(ContributionKind::Service, "sample.echo").has_value());
    CHECK_EQ(host.contributions().find(ContributionKind::Service, "sample.echo")->owner_id,
             std::string("ext.sample"));
    CHECK(host.loader().unload("ext.sample", 1000).ok);
    CHECK_EQ(host.contributions().by_owner("ext.sample").size(), std::size_t{0});
    // Unified tracked view lists the in-process record by track.
    bool saw_in_process = false;
    for (const auto& tracked : host.tracked_records()) {
      if (tracked.track == "in-process" && tracked.id == "ext.sample") {
        saw_in_process = true;
        CHECK(tracked.state == LoadState::Discovered);
      }
    }
    CHECK(saw_in_process);
    // The host component is unaffected by the extension lifecycle.
    CHECK(host.reconciler().is_running("host.comp"));
    CHECK(host.contributions().find(ContributionKind::Service, "host.svc").has_value());
  }

  return zftest::finish();
}