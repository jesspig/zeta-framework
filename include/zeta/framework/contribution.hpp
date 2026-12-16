#pragma once

// Contribution registry (IF-03 host side) and init levels.
//
// Six contribution kinds are recognized. Validation is per item: a
// rejected item returns E-REG-01 and is dropped, never affecting the
// host or sibling items.
//
// Duplicate (kind, name) semantics are identity-based:
//   - an existing entry whose payload marks it irreplaceable
//     ("replaceable": false, or "required": true) rejects any second
//     registration;
//   - an existing entry owned by someone else rejects registration
//     by a different owner;
//   - the same owner may replace its own slot; every registration
//     mints a fresh slot generation, and unregister_slot only removes
//     the entry when the caller's generation still matches (an
//     identity-checked inverse).
//
// Per-owner contribution count and payload bytes are capped by
// EvaluateLimits (defaults: 200 items, 1 MiB per payload).

#include <cstddef>
#include <cstdint>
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
// NOTE: init levels are a C++ extension with no TS counterpart (see
// docs/translation-alignment.md, F-08 disposition).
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

struct EvaluateLimits {
  std::size_t max_contributions = 200;
  std::size_t max_payload_bytes = 1048576;
};

struct Contribution {
  ContributionKind kind = ContributionKind::Service;
  std::string name;
  Value payload = Value::object({});
  std::string owner_id;
  // Registry-assigned slot identity. Excluded from value equality.
  std::uint64_t generation = 0;
  bool operator==(const Contribution& other) const {
    return kind == other.kind && name == other.name &&
           payload == other.payload && owner_id == other.owner_id;
  }
};

struct RegisterContributionResult {
  bool accepted = false;
  std::string code;
  std::string error;
  std::uint64_t generation = 0;
  explicit operator bool() const { return accepted; }
};

class ContributionRegistry {
 public:
  RegisterContributionResult register_typed(Contribution contribution);
  // Wire form used by the C ABI callback: unknown kind names, invalid
  // JSON, oversize payloads and per-kind validation failures all
  // reject this one item.
  RegisterContributionResult register_unchecked(std::string_view kind_name,
                                                std::string_view name,
                                                std::string_view payload_json,
                                                std::string owner_id);
  bool unregister(const std::string& owner_id, ContributionKind kind,
                  const std::string& name);
  bool unregister_slot(const std::string& owner_id, ContributionKind kind,
                       const std::string& name, std::uint64_t generation);
  std::size_t unregister_owner(const std::string& owner_id);
  std::optional<Contribution> find(ContributionKind kind, const std::string& name) const;
  std::vector<Contribution> list() const;
  std::vector<Contribution> list(ContributionKind kind) const;
  std::vector<Contribution> by_owner(const std::string& owner_id) const;
  std::size_t size() const;
  bool empty() const { return size() == 0; }

  void set_limits(EvaluateLimits limits);
  EvaluateLimits limits() const;

 private:
  friend class Reconciler;
  mutable std::mutex mu_;
  std::map<std::pair<ContributionKind, std::string>, Contribution> entries_;
  std::uint64_t next_generation_ = 1;
  EvaluateLimits limits_;
};

// Per-kind payload validation. Payload must be an object; required
// string fields per kind: coeffect.key, service.interface,
// resource.category (skills|prompts|themes) + resource.content,
// command.id, observer.event.
RegisterContributionResult validate_contribution(const Contribution& contribution);

}  // namespace zeta::framework
