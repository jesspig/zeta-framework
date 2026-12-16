#include "zeta/framework/reconcile.hpp"

#include <algorithm>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace zeta::framework {
namespace {

constexpr const char* kReloadError = "E-RELOAD-01";

bool contains(const std::vector<std::string>& values, const std::string& needle) {
  return std::find(values.begin(), values.end(), needle) != values.end();
}

void erase_value(std::vector<std::string>& values, const std::string& needle) {
  values.erase(std::remove(values.begin(), values.end(), needle), values.end());
}

std::pair<std::string, std::string> resource_fields(const Contribution& c) {
  const Value* category = c.payload.find("category");
  const Value* content = c.payload.find("content");
  return {category != nullptr && category->is_string() ? *category->as_string() : "",
          content != nullptr && content->is_string() ? *content->as_string() : ""};
}

}  // namespace

ReloadEligibility evaluate_eligibility(const EligibilityInput& input) {
  if (!input.manifest_ok) {
    return ReloadEligibility{
        false, "manifest gate failed at registration; reload downgraded"};
  }
  if (!input.digest_ok) {
    return ReloadEligibility{
        false, "digest gate failed at registration; reload downgraded"};
  }
  if (!input.level_ok) {
    return ReloadEligibility{
        false, "init level gate failed at registration; reload downgraded"};
  }
  return ReloadEligibility{true, ""};
}

ReconcileOutcome Reconciler::define_component(ComponentSpec spec) {
  if (!spec.id.empty() && specs_.contains(spec.id)) {
    return fail_outcome(kReloadError,
                        "duplicate component definition: " + spec.id);
  }
  return store_spec(std::move(spec));
}

ReconcileOutcome Reconciler::store_spec(ComponentSpec spec) {
  if (spec.id.empty()) {
    return fail_outcome(kReloadError, "component id must be non-empty");
  }
  for (auto& contribution : spec.contributions) {
    contribution.owner_id = spec.id;
    auto valid = validate_contribution(contribution);
    if (!valid.accepted) {
      return fail_outcome(valid.code.empty() ? "E-REG-01" : valid.code,
                          "component " + spec.id + " contribution " +
                              contribution.name + " rejected: " + valid.error);
    }
  }
  if (is_installed(spec.id)) {
    dispose_installed(spec.id);
  }
  const ReloadEligibility eligibility = evaluate_eligibility(spec.eligibility);
  ComponentRecord record;
  record.id = spec.id;
  record.eligible_for_reload = eligibility.eligible;
  record.downgrade_reason = eligibility.reason;
  const std::string component_id = spec.id;
  specs_[component_id] = std::move(spec);
  records_[component_id] = record;
  ReconcileOutcome outcome;
  outcome.ok = true;
  return outcome;
}

Reconciler::~Reconciler() {
  const auto order = start_order_;
  for (auto it = order.rbegin(); it != order.rend(); ++it) dispose_installed(*it);
  for (auto& [name, gates] : gates_) {
    for (auto& gate : gates) if (gate.provider) gate.provider->remove();
  }
  runtime_.dispose_realm(realm_);
}

void Reconciler::publish(Gate& gate, const Value& value) {
  if (gate.provider) gate.provider->remove();
  gate.provider.reset();
  if (gate.expected && *gate.expected != value) return;
  runtime::FiberSpec spec;
  spec.uid = "gate:" + std::to_string(realm_.id) + ":" + std::to_string(++sequence_);
  spec.realm = realm_;
  spec.provide = {gate.key};
  spec.values[gate.key.symbol] = value;
  auto result = runtime_.create(std::move(spec));
  if (result.error) throw std::runtime_error(result.error->message);
  gate.provider = result.fiber;
  if (auto error = gate.provider->refresh()) throw std::runtime_error(error->message);
}

runtime::CoeffectKey Reconciler::gate_for(const Requirement& requirement) {
  auto& gates = gates_[requirement.key];
  for (auto& gate : gates) if (gate.expected == requirement.expected) return gate.key;
  auto& gate = gates.emplace_back(Gate{requirement.expected, runtime::make_key(requirement.key), {}});
  auto value = values_.find(requirement.key);
  if (value != values_.end()) publish(gate, value->second);
  return gate.key;
}

void Reconciler::set_coeffect(std::string key, Value value) {
  values_[key] = value;
  for (auto& gate : gates_[key]) publish(gate, value);
  refresh_running();
}

bool Reconciler::erase_coeffect(const std::string& key) {
  if (!values_.erase(key)) return false;
  for (auto& gate : gates_[key]) {
    if (gate.provider) gate.provider->remove();
    gate.provider.reset();
  }
  refresh_running();
  return true;
}

std::optional<Reconciler::InstallFailure> Reconciler::install_fresh(
    const std::string& id, const ComponentSpec& spec) {
  runtime::FiberSpec fiber_spec;
  fiber_spec.uid = "component:" + std::to_string(realm_.id) + ":" + std::to_string(++sequence_) + ":" + id;
  fiber_spec.realm = realm_;
  for (const auto& requirement : spec.coeffect_requirements) {
    fiber_spec.inject.push_back(gate_for(requirement));
  }
  fiber_spec.apply = [this, spec](runtime::FiberContext&, const std::optional<Value>&) {
    if (spec.fail_on_install) throw std::runtime_error("install failed: " + spec.id);
    std::vector<runtime::Disposer> undo;
    try {
      for (const auto& contribution : spec.contributions) {
        auto registered = contributions_.register_typed(contribution);
        if (!registered.accepted) throw std::runtime_error(registered.error);
        undo.push_back([this, contribution, slot = registered.generation] {
          contributions_.unregister_slot(contribution.owner_id, contribution.kind,
                                         contribution.name, slot);
          return std::nullopt;
        });
        if (contribution.kind == ContributionKind::Resource) {
          auto [category, body] = resource_fields(contribution);
          auto synced = resources_.register_resource(category, contribution.name, body);
          if (!synced.ok) throw std::runtime_error("resource rejected: " + contribution.name);
          undo.push_back([this, category, name = contribution.name] {
            resources_.unregister_resource(category, name);
            return std::nullopt;
          });
        }
      }
    } catch (...) {
      std::reverse(undo.begin(), undo.end());
      runtime::compose_dispose(std::move(undo))();
      throw;
    }
    std::reverse(undo.begin(), undo.end());
    return runtime::Effect::disposer(runtime::compose_dispose(std::move(undo)));
  };
  auto added = runtime_.create(std::move(fiber_spec));
  if (added.error) return InstallFailure{added.error->message};
  auto error = added.fiber->refresh();
  ComponentRecord& record = records_[id];
  if (error || added.fiber->kind() == runtime::LifecycleState::Kind::Failed) {
    record.last_error = error ? error->message : added.fiber->state().error;
    added.fiber->remove();
    return InstallFailure{record.last_error};
  }
  record.fiber_id = added.fiber->uid();
  record.installed = true;
  record.running = added.fiber->kind() == runtime::LifecycleState::Kind::Active;
  record.last_error.clear();
  if (!contains(start_order_, id)) start_order_.push_back(id);
  return std::nullopt;
}

bool Reconciler::dispose_installed(const std::string& id) {
  auto record_it = records_.find(id);
  if (record_it == records_.end() || !record_it->second.installed ||
      !record_it->second.fiber_id.has_value()) {
    return true;
  }
  const runtime::FiberId fiber_id = *record_it->second.fiber_id;
  auto fiber = runtime_.fiber(fiber_id);
  if (fiber && fiber->remove()) return false;
  record_it->second.installed = false;
  record_it->second.running = false;
  record_it->second.fiber_id.reset();
  erase_value(start_order_, id);
  return true;
}

void Reconciler::refresh_running() {
  for (auto& entry : records_) {
    ComponentRecord& record = entry.second;
    if (!record.installed || !record.fiber_id.has_value()) {
      record.running = false;
      continue;
    }
    const auto info = runtime_.fiber(*record.fiber_id);
    record.running =
        info && info->kind() == runtime::LifecycleState::Kind::Active;
  }
}

ReconcileOutcome Reconciler::start_component(const std::string& id) {
  auto spec_it = specs_.find(id);
  if (spec_it == specs_.end()) {
    return fail_outcome(kReloadError, "unknown component: " + id);
  }
  if (is_installed(id)) {
    refresh_running();
    ReconcileOutcome outcome;
    outcome.ok = true;
    return outcome;
  }
  if (auto failure = install_fresh(id, spec_it->second)) {
    return fail_outcome(kReloadError,
                        "component " + id + " failed to install: " +
                            failure->message);
  }
  ReconcileOutcome outcome;
  outcome.ok = true;
  return outcome;
}

ReconcileOutcome Reconciler::stop_component(const std::string& id) {
  if (specs_.find(id) == specs_.end()) {
    return fail_outcome(kReloadError, "unknown component: " + id);
  }
  if (!dispose_installed(id)) {
    return fail_outcome(kReloadError,
                        "component " + id + " could not be disposed");
  }
  ReconcileOutcome outcome;
  outcome.ok = true;
  return outcome;
}

bool Reconciler::is_installed(const std::string& id) const {
  auto it = records_.find(id);
  return it != records_.end() && it->second.installed;
}

bool Reconciler::is_running(const std::string& id) const {
  auto it = records_.find(id);
  if (it == records_.end() || !it->second.installed ||
      !it->second.fiber_id.has_value()) {
    return false;
  }
  const auto info = runtime_.fiber(*it->second.fiber_id);
  return info && info->kind() == runtime::LifecycleState::Kind::Active;
}

ReconcilePlan Reconciler::plan(const std::vector<std::string>& desired_ids) const {
  ReconcilePlan result;
  const std::unordered_set<std::string> desired(desired_ids.begin(),
                                                desired_ids.end());
  const std::unordered_set<std::string> installed(start_order_.begin(),
                                                  start_order_.end());
  for (const auto& id : desired_ids) {
    if (installed.count(id) != 0) {
      result.unchanged.push_back(id);
    } else {
      result.to_start.push_back(id);
    }
  }
  for (auto it = start_order_.rbegin(); it != start_order_.rend(); ++it) {
    if (desired.count(*it) == 0) result.to_stop.push_back(*it);
  }
  return result;
}

ReconcileOutcome Reconciler::reconcile(
    const std::vector<std::string>& desired_ids) {
  ReconcileOutcome outcome;
  outcome.plan = plan(desired_ids);
  std::map<std::string, ComponentSpec> snapshot;
  for (const auto& id : start_order_) snapshot[id] = specs_.at(id);

  std::vector<std::string> started_now;
  auto rollback = [&]() {
    for (auto it = started_now.rbegin(); it != started_now.rend(); ++it) {
      dispose_installed(*it);
    }
    started_now.clear();
    for (const auto& id : start_order_) {
      (void)snapshot;
      (void)id;
    }
  };

  for (const auto& id : outcome.plan.to_start) {
    auto started = start_component(id);
    if (!started.ok) {
      rollback();
      outcome.ok = false;
      outcome.code = kReloadError;
      outcome.message =
          "reconcile aborted and rolled back: " + started.message;
      return outcome;
    }
    started_now.push_back(id);
  }
  std::vector<std::string> stopped_now;
  for (const auto& id : outcome.plan.to_stop) {
    auto stopped = stop_component(id);
    if (!stopped.ok) {
      rollback();
      for (const auto& stopped_id : stopped_now) {
        install_fresh(stopped_id, snapshot.at(stopped_id));
      }
      outcome.ok = false;
      outcome.code = kReloadError;
      outcome.message =
          "reconcile aborted and rolled back: " + stopped.message;
      return outcome;
    }
    stopped_now.push_back(id);
  }
  outcome.ok = true;
  return outcome;
}

ReloadOutcome Reconciler::reload_all(
    const std::vector<std::pair<std::string, ComponentSpec>>& new_specs) {
  ReloadOutcome outcome;
  std::vector<std::string> snapshot_order;
  std::map<std::string, ComponentSpec> snapshot_specs;
  for (const auto& id : start_order_) {
    const ComponentRecord& record = records_.at(id);
    if (!record.eligible_for_reload) {
      outcome.downgraded.push_back(id);
      continue;
    }
    snapshot_order.push_back(id);
    snapshot_specs[id] = specs_.at(id);
  }

  auto reinstall_snapshot = [&]() -> bool {
    bool all_ok = true;
    for (const auto& id : snapshot_order) {
      if (is_installed(id)) continue;
      specs_[id] = snapshot_specs[id];
      if (install_fresh(id, snapshot_specs[id]).has_value()) all_ok = false;
    }
    return all_ok;
  };

  for (auto it = snapshot_order.rbegin(); it != snapshot_order.rend(); ++it) {
    if (!dispose_installed(*it)) {
      const bool restored = reinstall_snapshot();
      outcome.ok = false;
      outcome.code = kReloadError;
      outcome.message =
          std::string("reload dispose failed for ") + *it +
          (restored ? "; snapshot restored" : "; snapshot restore incomplete");
      return outcome;
    }
  }

  std::vector<std::string> installed_now;
  for (const auto& entry : new_specs) {
    const std::string& id = entry.first;
    if (contains(outcome.downgraded, id)) continue;
    ComponentSpec spec = entry.second;
    spec.id = id;
    for (auto& contribution : spec.contributions) {
      contribution.owner_id = id;
    }
    auto defined = store_spec(spec);
    if (!defined.ok) {
      for (auto it = installed_now.rbegin(); it != installed_now.rend(); ++it) {
        dispose_installed(*it);
      }
      const bool restored = reinstall_snapshot();
      outcome.ok = false;
      outcome.code = kReloadError;
      outcome.message =
          "reload aborted and rolled back: " + defined.message +
          (restored ? "; snapshot restored" : "; snapshot restore incomplete");
      outcome.reloaded.clear();
      return outcome;
    }
    auto failure = install_fresh(id, specs_.at(id));
    if (failure.has_value()) {
      for (auto it = installed_now.rbegin(); it != installed_now.rend(); ++it) {
        dispose_installed(*it);
      }
      const bool restored = reinstall_snapshot();
      outcome.ok = false;
      outcome.code = kReloadError;
      outcome.message =
          "reload aborted and rolled back: component " + id +
          " failed to install: " + failure->message +
          (restored ? "; snapshot restored" : "; snapshot restore incomplete");
      outcome.reloaded.clear();
      return outcome;
    }
    installed_now.push_back(id);
    outcome.reloaded.push_back(id);
  }
  outcome.ok = true;
  return outcome;
}

std::optional<ComponentRecord> Reconciler::component(const std::string& id) const {
  auto it = records_.find(id);
  if (it == records_.end()) return std::nullopt;
  ComponentRecord copy = it->second;
  if (copy.installed && copy.fiber_id.has_value()) {
    const auto info = runtime_.fiber(*copy.fiber_id);
    copy.running =
        info && info->kind() == runtime::LifecycleState::Kind::Active;
  }
  return copy;
}

std::vector<ComponentRecord> Reconciler::components() const {
  std::vector<ComponentRecord> out;
  for (const auto& entry : records_) {
    if (auto record = component(entry.first)) out.push_back(*record);
  }
  return out;
}

}  // namespace zeta::framework