#pragma once

// Configuration reconciliation and transactional reload (IF-04).
//
// A component is a named bundle of contributions carried by one
// runtime fiber. Activation registers every contribution as a fiber
// effect (DR-03): the inverse unregisters it, so coeffect-driven
// deactivation and full dispose both clean up exactly. Whether a
// fiber activates is decided solely by its coeffect requirements
// (DR-01): init levels never enter this path.
//
// Reload eligibility is the conjunction of three gates judged at
// registration time: manifest valid, digest verified, init level
// sufficient. A component failing any gate is downgraded
// automatically at registration (recorded with the failing gate as
// the reason) and is skipped by reload, staying installed as-is.
//
// Prepare changed fibers against isolated slots, publish the registries
// together, then retire old fibers. Unchanged live fibers retain identity.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "zeta/framework/contribution.hpp"
#include "zeta/framework/resources.hpp"
#include "zeta/runtime/fiber.hpp"

namespace zeta::framework {

class ExtensionLoader;

struct EligibilityInput {
  bool manifest_ok = true;
  bool digest_ok = true;
  bool level_ok = true;
};

struct ReloadEligibility {
  bool eligible = true;
  std::string reason;
};

ReloadEligibility evaluate_eligibility(const EligibilityInput& input);

struct Requirement {
  std::string key;
  std::optional<Value> expected;
  bool operator==(const Requirement&) const = default;
  static Requirement present(std::string key) { return {std::move(key), {}}; }
  static Requirement equals(std::string key, Value value) {
    return {std::move(key), std::move(value)};
  }
};

struct ComponentSpec {
  std::string id;
  std::vector<Contribution> contributions;
  std::vector<Requirement> coeffect_requirements;
  EligibilityInput eligibility;
  // Fault-injection hook for reload tests: makes activation fail.
  bool fail_on_install = false;
  std::optional<std::string> code_key;
};

struct ComponentRecord {
  std::string id;
  std::optional<runtime::FiberId> fiber_id;
  bool installed = false;
  bool running = false;
  bool eligible_for_reload = true;
  std::string downgrade_reason;
  std::string last_error;
};

struct ReconcilePlan {
  std::vector<std::string> to_start;
  std::vector<std::string> to_stop;
  std::vector<std::string> unchanged;
  bool empty() const {
    return to_start.empty() && to_stop.empty();
  }
};

struct ReconcileOutcome {
  bool ok = false;
  std::string code;
  std::string message;
  ReconcilePlan plan;
};

struct ReloadOutcome {
  bool ok = false;
  std::string code;
  std::string message;
  std::vector<std::string> reloaded;
  std::vector<std::string> downgraded;
  std::vector<std::string> reused, restarted, retried, ended, parked, failed;
};

class Reconciler {
 public:
  Reconciler(runtime::Runtime& runtime, ContributionRegistry& contributions,
             ResourceRegistry& resources)
      : runtime_(runtime), contributions_(contributions), resources_(resources) {}

  Reconciler(runtime::Runtime& runtime, ExtensionLoader& loader, ResourceRegistry& resources);
  ReconcileOutcome define_component(ComponentSpec spec);
  ReconcileOutcome start_component(const std::string& id);
  ReconcileOutcome stop_component(const std::string& id);
  bool is_installed(const std::string& id) const;
  bool is_running(const std::string& id) const;

  ReconcilePlan plan(const std::vector<std::string>& desired_ids) const;
  ReconcileOutcome reconcile(const std::vector<std::string>& desired_ids);

  ReloadOutcome reload_all(
      const std::vector<std::pair<std::string, ComponentSpec>>& new_specs);

  std::optional<ComponentRecord> component(const std::string& id) const;
  std::vector<ComponentRecord> components() const;
  std::vector<std::string> started_ids() const { return start_order_; }

  ~Reconciler();
  void set_coeffect(std::string key, Value value);
  bool erase_coeffect(const std::string& key);

 private:
  struct Gate {
    std::optional<Value> expected;
    runtime::CoeffectKey key;
    std::shared_ptr<runtime::Fiber> provider;
  };
  void publish(Gate& gate, const Value& value);
  runtime::CoeffectKey gate_for(const Requirement& requirement);
  std::map<std::string, Value> values_;
  std::map<std::string, std::vector<Gate>> gates_;
  runtime::Realm realm_ = runtime::make_realm("reconcile");
  std::uint64_t sequence_ = 0;
  struct InstallFailure {
    std::string message;
  };
  // Validates and stores a spec (internal path used by reload,
  // which replaces specs transactionally). Public define_component
  // additionally rejects duplicate ids deterministically.
  ReconcileOutcome store_spec(ComponentSpec spec);
  std::optional<InstallFailure> install_fresh(const std::string& id,
                                              const ComponentSpec& spec);
  bool dispose_installed(const std::string& id);
  void refresh_running();
  ReconcileOutcome fail_outcome(std::string code, std::string message) const {
    ReconcileOutcome outcome;
    outcome.ok = false;
    outcome.code = std::move(code);
    outcome.message = std::move(message);
    return outcome;
  }

  struct Targets {
    ContributionRegistry* contributions;
    ResourceRegistry* resources;
    std::map<std::pair<ContributionKind, std::string>, std::uint64_t> slots;
  };
  std::map<std::string, std::shared_ptr<Targets>> targets_;
  std::shared_ptr<Targets> staging_;
  const ExtensionLoader* loader_ = nullptr;
  ReloadEligibility eligibility_for(const ComponentSpec& spec) const;
  runtime::Runtime& runtime_;
  ContributionRegistry& contributions_;
  ResourceRegistry& resources_;
  std::map<std::string, ComponentSpec> specs_;
  std::map<std::string, ComponentRecord> records_;
  std::vector<std::string> start_order_;
};

}  // namespace zeta::framework
