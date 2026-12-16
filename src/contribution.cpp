#include "zeta/framework/contribution.hpp"

#include <array>

#include "zeta/runtime/json.hpp"

namespace zeta::framework {
namespace {

RegisterContributionResult reject(std::string message) {
  return RegisterContributionResult{false, "E-REG-01", std::move(message), 0};
}

const Value* required_string(const Value& payload, const char* field) {
  const Value* v = payload.find(field);
  if (v == nullptr || !v->is_string() || v->as_string()->empty()) return nullptr;
  return v;
}

bool payload_flag(const Value& payload, const char* field, bool expected) {
  const Value* v = payload.find(field);
  return v != nullptr && v->is_bool() && (*v->as_bool() == expected);
}

bool is_irreplaceable(const Contribution& existing) {
  return payload_flag(existing.payload, "replaceable", false) ||
         payload_flag(existing.payload, "required", true);
}

}  // namespace

const char* init_level_name(InitLevel level) {
  switch (level) {
    case InitLevel::Bootstrap: return "bootstrap";
    case InitLevel::Core: return "core";
    case InitLevel::Ready: return "ready";
    case InitLevel::Full: return "full";
  }
  return "unknown";
}

const char* contribution_kind_name(ContributionKind kind) {
  switch (kind) {
    case ContributionKind::Coeffect: return "coeffect";
    case ContributionKind::Fiber: return "fiber";
    case ContributionKind::Service: return "service";
    case ContributionKind::Resource: return "resource";
    case ContributionKind::Command: return "command";
    case ContributionKind::Observer: return "observer";
  }
  return "unknown";
}

std::optional<ContributionKind> contribution_kind_from_name(std::string_view name) {
  if (name == "coeffect") return ContributionKind::Coeffect;
  if (name == "fiber") return ContributionKind::Fiber;
  if (name == "service") return ContributionKind::Service;
  if (name == "resource") return ContributionKind::Resource;
  if (name == "command") return ContributionKind::Command;
  if (name == "observer") return ContributionKind::Observer;
  return std::nullopt;
}

RegisterContributionResult validate_contribution(const Contribution& contribution) {
  if (contribution.name.empty()) {
    return reject("contribution name must be non-empty");
  }
  if (!contribution.payload.is_object()) {
    return reject("contribution payload must be a JSON object");
  }
  const Value& payload = contribution.payload;
  switch (contribution.kind) {
    case ContributionKind::Coeffect:
      if (required_string(payload, "key") == nullptr) {
        return reject("coeffect contribution requires payload.key (non-empty string)");
      }
      break;
    case ContributionKind::Fiber:
      break;
    case ContributionKind::Service:
      if (required_string(payload, "interface") == nullptr) {
        return reject("service contribution requires payload.interface (non-empty string)");
      }
      break;
    case ContributionKind::Resource: {
      const Value* category = required_string(payload, "category");
      if (category == nullptr) {
        return reject("resource contribution requires payload.category");
      }
      const std::string& c = *category->as_string();
      if (c != "skills" && c != "prompts" && c != "themes") {
        return reject("resource category must be skills, prompts or themes");
      }
      if (payload.find("content") == nullptr ||
          !payload.find("content")->is_string()) {
        return reject("resource contribution requires payload.content (string)");
      }
      break;
    }
    case ContributionKind::Command:
      if (required_string(payload, "id") == nullptr) {
        return reject("command contribution requires payload.id (non-empty string)");
      }
      break;
    case ContributionKind::Observer:
      if (required_string(payload, "event") == nullptr) {
        return reject("observer contribution requires payload.event (non-empty string)");
      }
      break;
  }
  return RegisterContributionResult{true, "", "", 0};
}

RegisterContributionResult ContributionRegistry::register_typed(Contribution contribution) {
  auto valid = validate_contribution(contribution);
  if (!valid.accepted) return valid;
  {
    auto serialized = runtime::serialize_json(contribution.payload);
    if (!serialized.ok()) {
      return reject("contribution payload is not serializable");
    }
    const std::lock_guard<std::mutex> lock(mu_);
    if (serialized.text->size() > limits_.max_payload_bytes) {
      return reject("contribution payload exceeds max_payload_bytes limit");
    }
  }
  const std::lock_guard<std::mutex> lock(mu_);
  const auto key = std::make_pair(contribution.kind, contribution.name);
  auto existing_it = entries_.find(key);
  const bool replacing = existing_it != entries_.end();
  if (replacing) {
    const Contribution& existing = existing_it->second;
    if (is_irreplaceable(existing)) {
      return reject("contribution is irreplaceable: " +
                    std::string(contribution_kind_name(contribution.kind)) +
                    ":" + contribution.name);
    }
    if (existing.owner_id != contribution.owner_id) {
      return reject("contribution already registered by another owner: " +
                    std::string(contribution_kind_name(contribution.kind)) +
                    ":" + contribution.name + " (owner " +
                    existing.owner_id + ")");
    }
  } else {
    std::size_t owned = 0;
    for (const auto& entry : entries_) {
      if (entry.second.owner_id == contribution.owner_id) ++owned;
    }
    if (owned >= limits_.max_contributions) {
      return reject("contribution limit exceeded for owner " +
                    contribution.owner_id);
    }
  }
  contribution.generation = next_generation_++;
  const std::uint64_t generation = contribution.generation;
  entries_[key] = std::move(contribution);
  return RegisterContributionResult{true, "", "", generation};
}

RegisterContributionResult ContributionRegistry::register_unchecked(
    std::string_view kind_name, std::string_view name,
    std::string_view payload_json, std::string owner_id) {
  if (payload_json.size() > limits().max_payload_bytes) {
    return reject("contribution payload exceeds max_payload_bytes limit");
  }
  const auto kind = contribution_kind_from_name(kind_name);
  if (!kind.has_value()) {
    return reject("unknown contribution kind: " + std::string(kind_name));
  }
  auto parsed = runtime::parse_json(payload_json);
  if (!parsed.ok()) {
    return reject(parsed.error ? parsed.error->message : "payload is not valid JSON");
  }
  Contribution contribution;
  contribution.kind = *kind;
  contribution.name = std::string(name);
  contribution.payload = std::move(*parsed.value);
  contribution.owner_id = std::move(owner_id);
  return register_typed(std::move(contribution));
}

bool ContributionRegistry::unregister(const std::string& owner_id,
                                      ContributionKind kind,
                                      const std::string& name) {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = entries_.find({kind, name});
  if (it == entries_.end() || it->second.owner_id != owner_id) return false;
  entries_.erase(it);
  return true;
}

bool ContributionRegistry::unregister_slot(const std::string& owner_id,
                                           ContributionKind kind,
                                           const std::string& name,
                                           std::uint64_t generation) {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = entries_.find({kind, name});
  if (it == entries_.end() || it->second.owner_id != owner_id ||
      it->second.generation != generation) {
    return false;
  }
  entries_.erase(it);
  return true;
}

std::size_t ContributionRegistry::unregister_owner(const std::string& owner_id) {
  const std::lock_guard<std::mutex> lock(mu_);
  std::size_t removed = 0;
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->second.owner_id == owner_id) {
      it = entries_.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  return removed;
}

std::optional<Contribution> ContributionRegistry::find(
    ContributionKind kind, const std::string& name) const {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = entries_.find({kind, name});
  if (it == entries_.end()) return std::nullopt;
  return it->second;
}

std::vector<Contribution> ContributionRegistry::list() const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<Contribution> out;
  out.reserve(entries_.size());
  for (const auto& kv : entries_) out.push_back(kv.second);
  return out;
}

std::vector<Contribution> ContributionRegistry::list(ContributionKind kind) const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<Contribution> out;
  for (const auto& kv : entries_) {
    if (kv.first.first == kind) out.push_back(kv.second);
  }
  return out;
}

std::vector<Contribution> ContributionRegistry::by_owner(
    const std::string& owner_id) const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<Contribution> out;
  for (const auto& kv : entries_) {
    if (kv.second.owner_id == owner_id) out.push_back(kv.second);
  }
  return out;
}

std::size_t ContributionRegistry::size() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return entries_.size();
}

void ContributionRegistry::set_limits(EvaluateLimits limits) {
  const std::lock_guard<std::mutex> lock(mu_);
  limits_ = limits;
}

EvaluateLimits ContributionRegistry::limits() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return limits_;
}

}  // namespace zeta::framework
