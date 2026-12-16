#include "test_framework.hpp"

#include "zeta/framework/contribution.hpp"

using namespace zeta::framework;

namespace {

Contribution make(ContributionKind kind, const std::string& name, Value payload) {
  Contribution c;
  c.kind = kind;
  c.name = name;
  c.payload = std::move(payload);
  c.owner_id = "ext.test";
  return c;
}

}  // namespace

int main() {
  // Kind wire names round-trip.
  CHECK_EQ(std::string(contribution_kind_name(ContributionKind::Coeffect)), std::string("coeffect"));
  CHECK_EQ(std::string(contribution_kind_name(ContributionKind::Fiber)), std::string("fiber"));
  CHECK_EQ(std::string(contribution_kind_name(ContributionKind::Service)), std::string("service"));
  CHECK_EQ(std::string(contribution_kind_name(ContributionKind::Resource)), std::string("resource"));
  CHECK_EQ(std::string(contribution_kind_name(ContributionKind::Command)), std::string("command"));
  CHECK_EQ(std::string(contribution_kind_name(ContributionKind::Observer)), std::string("observer"));
  CHECK(contribution_kind_from_name("coeffect") == ContributionKind::Coeffect);
  CHECK(contribution_kind_from_name("observer") == ContributionKind::Observer);
  CHECK(!contribution_kind_from_name("bogus").has_value());
  CHECK(!contribution_kind_from_name("").has_value());

  // Init level names.
  CHECK_EQ(std::string(init_level_name(InitLevel::Bootstrap)), std::string("bootstrap"));
  CHECK_EQ(std::string(init_level_name(InitLevel::Core)), std::string("core"));
  CHECK_EQ(std::string(init_level_name(InitLevel::Ready)), std::string("ready"));
  CHECK_EQ(std::string(init_level_name(InitLevel::Full)), std::string("full"));

  ContributionRegistry registry;

  // One valid item per kind.
  CHECK(registry.register_typed(make(ContributionKind::Coeffect, "feature.x",
                                     Value::object({{"key", Value::string("feature.x")}})))
            .accepted);
  CHECK(registry.register_typed(make(ContributionKind::Fiber, "f1",
                                     Value::object({{"name", Value::string("f1")}})))
            .accepted);
  CHECK(registry.register_typed(make(ContributionKind::Service, "svc",
                                     Value::object({{"interface", Value::string("svc.if")}})))
            .accepted);
  CHECK(registry.register_typed(make(ContributionKind::Resource, "skill1",
                                     Value::object({{"category", Value::string("skills")},
                                                    {"content", Value::string("body")}})))
            .accepted);
  CHECK(registry.register_typed(make(ContributionKind::Command, "cmd1",
                                     Value::object({{"id", Value::string("cmd1")}})))
            .accepted);
  CHECK(registry.register_typed(make(ContributionKind::Observer, "obs1",
                                     Value::object({{"event", Value::string("obs.event")}})))
            .accepted);
  CHECK_EQ(registry.size(), std::size_t{6});
  CHECK_EQ(registry.list(ContributionKind::Service).size(), std::size_t{1});
  CHECK_EQ(registry.by_owner("ext.test").size(), std::size_t{6});
  CHECK(registry.by_owner("ext.other").empty());

  // Per-item rejection: only the bad item is dropped (E-REG-01).
  auto bad_service = registry.register_typed(
      make(ContributionKind::Service, "bad", Value::object({})));
  CHECK(!bad_service.accepted);
  CHECK_EQ(bad_service.code, std::string("E-REG-01"));
  CHECK(!registry.register_typed(make(ContributionKind::Coeffect, "bad2",
                                      Value::object({{"nope", Value::i64(1)}})))
             .accepted);
  CHECK(!registry.register_typed(make(ContributionKind::Resource, "bad3",
                                      Value::object({{"category", Value::string("widgets")},
                                                     {"content", Value::string("x")}})))
             .accepted);
  CHECK(!registry.register_typed(make(ContributionKind::Resource, "bad4",
                                      Value::object({{"category", Value::string("themes")}})))
             .accepted);
  CHECK(!registry.register_typed(make(ContributionKind::Command, "bad5",
                                      Value::object({})))
             .accepted);
  CHECK(!registry.register_typed(make(ContributionKind::Observer, "bad6",
                                      Value::object({})))
             .accepted);
  CHECK(!registry.register_typed(make(ContributionKind::Service, "",
                                      Value::object({{"interface", Value::string("x")}})))
             .accepted);
  CHECK(!registry.register_typed(
             make(ContributionKind::Service, "bad7", Value::array({})))
             .accepted);
  CHECK_EQ(registry.size(), std::size_t{6});

  // Wire registration: unknown kind, bad JSON, good payload.
  CHECK(!registry.register_unchecked("nope-kind", "x", "{}", "ext.test").accepted);
  CHECK(!registry.register_unchecked("service", "x", "{broken", "ext.test").accepted);
  auto wire = registry.register_unchecked(
      "service", "wire.svc", "{\"interface\":\"wire.if\"}", "ext.wire");
  CHECK(wire.accepted);
  CHECK_EQ(registry.size(), std::size_t{7});
  {
    auto found = registry.find(ContributionKind::Service, "wire.svc");
    CHECK(found.has_value());
    if (found) CHECK_EQ(found->owner_id, std::string("ext.wire"));
  }

  // Duplicate (kind, name): another owner is rejected; the same
  // owner replaces its own slot with a fresh generation.
  CHECK(!registry.register_typed(make(ContributionKind::Service, "wire.svc",
                                     Value::object({{"interface", Value::string("wire.if2")}})))
             .accepted);
  CHECK_EQ(registry.size(), std::size_t{7});
  auto replaced = registry.register_unchecked(
      "service", "wire.svc", "{\"interface\":\"wire.if2\"}", "ext.wire");
  CHECK(replaced.accepted);
  CHECK(replaced.generation != 0);
  CHECK(replaced.generation != wire.generation);
  {
    auto found = registry.find(ContributionKind::Service, "wire.svc");
    CHECK(found.has_value());
    if (found) {
      const Value* iface = found->payload.find("interface");
      CHECK(iface != nullptr);
      if (iface != nullptr) CHECK_EQ(*iface->as_string(), std::string("wire.if2"));
    }
  }

  // Unregister respects ownership and slot identity: the stale
  // generation from the first wire registration no longer removes
  // the replacement; the current generation does.
  CHECK(!registry.unregister("ext.wrong", ContributionKind::Service, "wire.svc"));
  CHECK(!registry.unregister("ext.test", ContributionKind::Service, "wire.svc"));
  CHECK(!registry.unregister_slot("ext.wire", ContributionKind::Service,
                                  "wire.svc", wire.generation));
  CHECK(registry.unregister_slot("ext.wire", ContributionKind::Service,
                                 "wire.svc", replaced.generation));
  CHECK_EQ(registry.size(), std::size_t{6});
  CHECK_EQ(registry.unregister_owner("ext.test"), std::size_t{6});
  CHECK_EQ(registry.size(), std::size_t{0});
  CHECK_EQ(registry.unregister_owner("ext.wire"), std::size_t{0});
  CHECK(registry.empty());

  // Irreplaceable entries reject any second registration.
  {
    ContributionRegistry locked;
    auto first = locked.register_typed(make(
        ContributionKind::Service, "locked.svc",
        Value::object({{"interface", Value::string("locked.if")},
                       {"replaceable", Value::boolean(false)}})));
    CHECK(first.accepted);
    CHECK(!locked.register_typed(make(
               ContributionKind::Service, "locked.svc",
               Value::object({{"interface", Value::string("other.if")}})))
               .accepted);
    CHECK_EQ(locked.size(), std::size_t{1});
    ContributionRegistry required_reg;
    CHECK(required_reg
              .register_typed(make(ContributionKind::Service, "req.svc",
                                   Value::object({{"interface", Value::string("req.if")},
                                                  {"required", Value::boolean(true)}})))
              .accepted);
    CHECK(!required_reg
               .register_typed(make(ContributionKind::Service, "req.svc",
                                    Value::object({{"interface", Value::string("req2.if")}})))
               .accepted);
  }

  // Limits: per-owner count and payload bytes reject single items.
  {
    ContributionRegistry limited;
    limited.set_limits(EvaluateLimits{2, 1048576});
    CHECK(limited.register_unchecked("service", "l1", "{\"interface\":\"i1\"}", "owner.l")
              .accepted);
    CHECK(limited.register_unchecked("service", "l2", "{\"interface\":\"i2\"}", "owner.l")
              .accepted);
    CHECK(!limited.register_unchecked("service", "l3", "{\"interface\":\"i3\"}", "owner.l")
               .accepted);
    CHECK_EQ(limited.size(), std::size_t{2});
    ContributionRegistry tiny;
    tiny.set_limits(EvaluateLimits{200, 8});
    CHECK(!tiny.register_unchecked("service", "big",
                                   "{\"interface\":\"way-too-long-for-limit\"}", "owner.t")
               .accepted);
  }

  return zftest::finish();
}