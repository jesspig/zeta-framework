#pragma once

// Contribution registry (IF-03 host side) and init levels.
//
// Six contribution kinds are recognized. Validation is per item: a
// rejected item returns E-REG-01 and is dropped, never affecting the
// host or sibling items. Registration replaces an existing entry with
// the same (kind, name). Every registration happens inside a fiber
// activation effect in the full host (DR-03); the registry itself only
// stores entries and removals, with unregister as the inverse.

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "zeta/framework/objects.hpp"

namespace zeta::framework {

// Host init levels. A level gates host-service readiness for plugin
// init only; it never changes runtime coeffect activation (DR-01).
enum class InitLevel : std::uint32_t {
  Bootstrap = 0,
  Core = 1,
  Ready = 2,
  Full = 3,
};

const char* init_level_name(InitLevel level);

enum class ContributionKind { Coeffect, Fiber, Service, Resource, Command, Observer };

const char* contribution_kind_name(ContributionKind kind);
std::optional<ContributionKind> contribution_kind_from_name(std::string_view name);

struct Contribution {
  ContributionKind kind = ContributionKind::Service;
  std::string name;
  Value payload = Value::object({});
  std::string owner_id;
  bool operator==(const Contribution& other) const {
    return kind == other.kind && name == other.name &&
           payload == other.payload && owner_id == other.owner_id;
  }
};

struct RegisterContributionResult {
  bool accepted = false;
  std::string code;
  std::string error;
  explicit operator bool() const { return accepted; }
};

class ContributionRegistry {
 public:
  RegisterContributionResult register_typed(Contribution contribution);
  // Wire form used by the C ABI callback: unknown kind names, invalid
  // JSON and per-kind validation failures all reject this one item.
  RegisterContributionResult register_unchecked(std::string_view kind_name,
                                                std::string_view name,
                                                std::string_view payload_json,
                                                std::string owner_id);
  bool unregister(const std::string& owner_id, ContributionKind kind,
                  const std::string& name);
  std::size_t unregister_owner(const std::string& owner_id);
  std::optional<Contribution> find(ContributionKind kind, const std::string& name) const;
  std::vector<Contribution> list() const;
  std::vector<Contribution> list(ContributionKind kind) const;
  std::vector<Contribution> by_owner(const std::string& owner_id) const;
  std::size_t size() const;
  bool empty() const { return size() == 0; }

 private:
  mutable std::mutex mu_;
  std::map<std::pair<ContributionKind, std::string>, Contribution> entries_;
};

// Per-kind payload validation. Payload must be an object; required
// string fields per kind: coeffect.key, service.interface,
// resource.category (skills|prompts|themes) + resource.content,
// command.id, observer.event.
RegisterContributionResult validate_contribution(const Contribution& contribution);

}  // namespace zeta::framework
