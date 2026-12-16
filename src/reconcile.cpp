#include "zeta/framework/reconcile.hpp"

#include "zeta/framework/loader.hpp"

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

Reconciler::Reconciler(runtime::Runtime& runtime, ExtensionLoader& loader,
                       ResourceRegistry& resources)
    : Reconciler(runtime, loader.contributions(), resources) {
  loader_ = &loader;
}

ReloadEligibility Reconciler::eligibility_for(const ComponentSpec& spec) const {
  auto gates = spec.eligibility;
  if (loader_) {
    if (auto record = loader_->record(spec.id)) {
      gates.manifest_ok &= record->has_manifest && record->state != LoadState::Skipped;
      gates.digest_ok &= record->variant && !record->variant->sha256.empty() &&
                         (record->state == LoadState::Loaded || record->state == LoadState::Active);
      gates.level_ok &= record->initialized && !record->init_deferred;
    }
  }
  return evaluate_eligibility(gates);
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
  ReconcileOutcome outcome;
  std::erase_if(spec.contributions, [&](Contribution& contribution) {
    contribution.owner_id = spec.id;
    auto valid = validate_contribution(contribution);
    if (valid.accepted) return false;
    outcome.code = valid.code;
    outcome.message += "component " + spec.id + " contribution " +
                       contribution.name + " rejected: " + valid.error + "\n";
    return true;
  });
  if (!outcome.code.empty() && spec.contributions.empty()) return outcome;
  if (is_installed(spec.id) && !dispose_installed(spec.id)) {
    return fail_outcome(kReloadError, "dispose failed: " + spec.id);
  }
  const ReloadEligibility eligibility = eligibility_for(spec);
  ComponentRecord record;
  record.id = spec.id;
  record.eligible_for_reload = eligibility.eligible;
  record.downgrade_reason = eligibility.reason;
  const std::string component_id = spec.id;
  specs_[component_id] = std::move(spec);
  records_[component_id] = record;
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
  auto target = staging_ ? staging_ : std::make_shared<Targets>(Targets{&contributions_, &resources_, {}});
  fiber_spec.apply = [target, spec](runtime::FiberContext&, const std::optional<Value>&) {
    if (spec.fail_on_install) throw std::runtime_error("install failed: " + spec.id);
    std::vector<runtime::Disposer> undo;
    try {
      for (const auto& contribution : spec.contributions) {
        auto registered = target->contributions->register_typed(contribution);
        if (!registered.accepted) throw std::runtime_error(registered.error);
        target->slots[{contribution.kind, contribution.name}] = registered.generation;
        undo.push_back([target, contribution, slot = registered.generation] {
          if (target->contributions->unregister_slot(contribution.owner_id,
                  contribution.kind, contribution.name, slot) &&
              contribution.kind == ContributionKind::Resource) {
            target->resources->unregister_resource(resource_fields(contribution).first,
                                                   contribution.name);
          }
          target->slots.erase({contribution.kind, contribution.name});
          return std::nullopt;
        });
        if (contribution.kind == ContributionKind::Resource) {
          auto [category, body] = resource_fields(contribution);
          auto synced = target->resources->register_resource(category, contribution.name, body);
          if (!synced.ok) throw std::runtime_error("resource rejected: " + contribution.name);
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
  targets_[id] = target;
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
  const bool failed = fiber && fiber->remove().has_value();
  if (failed && fiber->kind() != runtime::LifecycleState::Kind::Disposed) return false;
  targets_.erase(id);
  record_it->second.installed = false;
  record_it->second.running = false;
  record_it->second.fiber_id.reset();
  erase_value(start_order_, id);
  return !failed;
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
  const auto original = start_order_;
  std::vector<std::string> started;
  auto rollback = [&](const std::string& reason) {
    bool restored = true;
    for (auto it = started.rbegin(); it != started.rend(); ++it) {
      if (!dispose_installed(*it)) restored = false;
    }
    for (const auto& id : original) {
      if (!is_installed(id) && install_fresh(id, specs_.at(id))) restored = false;
    }
    if (restored) start_order_ = original;
    outcome.code = kReloadError;
    outcome.message = "reconcile aborted and rolled back: " + reason +
        (restored ? "; snapshot restored" : "; snapshot restore incomplete");
    return outcome;
  };
  for (const auto& id : outcome.plan.to_start) {
    auto result = start_component(id);
    if (!result.ok) return rollback(result.message);
    started.push_back(id);
  }
  for (const auto& id : outcome.plan.to_stop) {
    auto result = stop_component(id);
    if (!result.ok) return rollback(result.message);
  }
  outcome.ok = true;
  return outcome;
}

ReloadOutcome Reconciler::reload_all(
    const std::vector<std::pair<std::string, ComponentSpec>>& new_specs) {
  ReloadOutcome outcome;
  const auto order = start_order_;
  const auto records = records_;
  const auto specs = specs_;
  const auto targets = targets_;
  ContributionRegistry pending;
  ResourceRegistry resources;
  std::vector<std::string> retiring, prepared;
  std::map<std::string, ComponentSpec> changes;
  std::unordered_set<std::string> desired;
  bool published = false;
  auto abort = [&](const std::string& id, const std::string& message) {
    staging_.reset();
    bool restored = true;
    for (auto it = prepared.rbegin(); it != prepared.rend(); ++it) {
      if (!dispose_installed(*it)) restored = false;
    }
    if (published) {
      // Cleanup may have stopped only a suffix. Preserve slot identity for
      // the old fibers that are still running and still own their inverses.
      std::scoped_lock lock(contributions_.mu_, resources_.mu_);
      for (const auto& old : retiring) {
        for (const auto& [key, slot] : targets.at(old)->slots) {
          auto it = pending.entries_.find(key);
          if (it == pending.entries_.end() || it->second.generation != slot) continue;
          if (!contributions_.entries_.try_emplace(key, it->second).second) {
            restored = false;
            continue;
          }
          if (key.first == ContributionKind::Resource) {
            auto resource = std::make_pair(resource_fields(it->second).first, key.second);
            if (resources.entries_.contains(resource)) {
              resources_.entries_.try_emplace(resource, resources.entries_.at(resource));
            }
          }
        }
      }
    }
    specs_ = specs;
    records_ = records;
    targets_ = targets;
    start_order_ = order;
    for (const auto& old : order) {
      if (runtime_.fiber(*records.at(old).fiber_id)) continue;
      records_[old].installed = records_[old].running = false;
      records_[old].fiber_id.reset();
      if (install_fresh(old, specs.at(old))) {
        erase_value(start_order_, old);
        restored = false;
      }
    }
    outcome.failed.push_back(id);
    outcome.code = kReloadError;
    outcome.message = "reload aborted and rolled back: " + message +
        (restored ? "; snapshot restored" : "; snapshot restore incomplete");
    return outcome;
  };
  for (auto [id, spec] : new_specs) {
    if (!desired.insert(id).second) return abort(id, "duplicate component: " + id);
    spec.id = id;
    if (!eligibility_for(spec).eligible ||
        (is_installed(id) && !eligibility_for(specs.at(id)).eligible)) {
      outcome.downgraded.push_back(id);
      continue;
    }
    for (auto& item : spec.contributions) item.owner_id = id;
    if (is_running(id)) {
      const auto& old = specs.at(id);
      bool same = old.code_key || spec.code_key ? old.code_key == spec.code_key :
          old.contributions == spec.contributions &&
          old.coeffect_requirements == spec.coeffect_requirements &&
          old.fail_on_install == spec.fail_on_install;
      if (same) {
        outcome.reused.push_back(id);
        continue;
      }
    }
    changes.emplace(id, std::move(spec));
  }
  for (const auto& id : order) {
    if (desired.contains(id) && !changes.contains(id)) continue;
    if (!eligibility_for(specs.at(id)).eligible) {
      outcome.downgraded.push_back(id);
      continue;
    }
    retiring.push_back(id);
  }
  // Detect concurrent native registrations before publishing either table.
  std::uint64_t generation;
  decltype(resources.entries_) previous_resources;
  decltype(pending.entries_) previous_entries;
  {
    std::scoped_lock lock(contributions_.mu_, resources_.mu_);
    previous_entries = pending.entries_ = contributions_.entries_;
    generation = pending.next_generation_ = contributions_.next_generation_;
    pending.limits_ = contributions_.limits_;
    previous_resources = resources.entries_ = resources_.entries_;
  }
  for (const auto& id : retiring) {
    for (auto& [key, slot] : targets.at(id)->slots) {
      auto entry = pending.entries_.find(key);
      if (entry == pending.entries_.end() || entry->second.generation != slot) continue;
      if (key.first == ContributionKind::Resource) {
        resources.unregister_resource(resource_fields(entry->second).first, key.second);
      }
      pending.entries_.erase(entry);
    }
    targets_.erase(id);
    auto& record = records_[id];
    record.installed = record.running = false;
    record.fiber_id.reset();
    if (!desired.contains(id)) erase_value(start_order_, id);
  }
  for (const auto& [id, input] : new_specs) {
    if (!changes.contains(id)) continue;
    auto defined = store_spec(std::move(changes.at(id)));
    if (!defined.ok) return abort(id, defined.message);
    outcome.message += defined.message;
    staging_ = std::make_shared<Targets>(Targets{&pending, &resources, {}});
    if (auto failure = install_fresh(id, specs_.at(id))) return abort(id, failure->message);
    staging_.reset();
    prepared.push_back(id);
  }
  {
    std::scoped_lock lock(contributions_.mu_, resources_.mu_);
    if (contributions_.next_generation_ != generation || contributions_.entries_ != previous_entries ||
        resources_.entries_ != previous_resources ||
        contributions_.limits_.max_payload_bytes != pending.limits_.max_payload_bytes ||
        contributions_.limits_.max_contributions != pending.limits_.max_contributions) {
      return abort("", "registries changed during reload");
    }
    pending.entries_.swap(contributions_.entries_);
    resources.entries_.swap(resources_.entries_);
    contributions_.next_generation_ = pending.next_generation_;
    published = true;
    for (const auto& id : prepared) {
      targets_.at(id)->contributions = &contributions_;
      targets_.at(id)->resources = &resources_;
    }
  }
  for (auto it = retiring.rbegin(); it != retiring.rend(); ++it) {
    auto fiber = runtime_.fiber(*records.at(*it).fiber_id);
    if (fiber && fiber->remove()) return abort(*it, "retired fiber cleanup failed: " + *it);
  }
  outcome.ok = true;
  outcome.reloaded = prepared;
  for (const auto& id : prepared) {
    if (!is_running(id)) outcome.parked.push_back(id);
    else if (records.contains(id) && !records.at(id).last_error.empty()) outcome.retried.push_back(id);
    else outcome.restarted.push_back(id);
  }
  for (const auto& id : retiring) if (!desired.contains(id)) outcome.ended.push_back(id);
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