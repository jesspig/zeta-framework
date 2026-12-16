#pragma once

// Object layer (IF-01): Contract, Document and Delta value semantics on
// top of the runtime unified Value model.
//
// A Contract describes the top-level fields of a Document body (which is
// always a JSON object). Unknown body fields are allowed (forward
// compatibility); a missing field with a default is filled by
// apply_defaults and counts as satisfied during validation.
//
// Delta is a reversible patch between two Documents of the same
// contract. diff() captures the previous value of every changed leaf so
// inverse() reconstructs the original exactly. Paths are dot-joined
// object keys; arrays and scalars are replaced as whole values.

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <variant>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "zeta/runtime/value.hpp"

namespace zeta::framework {

using runtime::Value;
using runtime::ValueType;

enum class FieldType { Any, Null, Bool, I64, U64, F64, String, Bytes, Array, Object };

const char* field_type_name(FieldType type);
bool value_matches(FieldType type, const Value& value);

struct ContractField {
  std::string name;
  FieldType type = FieldType::Any;
  bool required = false;
  bool has_default = false;
  Value default_value;
};

struct FieldError {
  std::string field;
  std::string code;
  std::string message;
};

struct ValidationResult {
  std::vector<FieldError> errors;
  bool ok() const { return errors.empty(); }
};

class Contract {
 public:
  Contract() = default;
  Contract(std::string name, std::int32_t version);

  // Builder: redeclaring a field name replaces the previous declaration.
  Contract& field(std::string name, FieldType type, bool required = false);
  Contract& field_with_default(std::string name, FieldType type, Value default_value);

  const std::string& name() const { return name_; }
  std::int32_t version() const { return version_; }
  const std::vector<ContractField>& fields() const { return fields_; }

  ValidationResult validate(const Value& body) const;
  Value apply_defaults(Value body) const;

  bool operator==(const Contract& other) const {
    return name_ == other.name_ && version_ == other.version_ &&
           fields_.size() == other.fields_.size() &&
           [&] {
             for (std::size_t i = 0; i < fields_.size(); ++i) {
               const auto& a = fields_[i];
               const auto& b = other.fields_[i];
               if (a.name != b.name || a.type != b.type ||
                   a.required != b.required ||
                   a.has_default != b.has_default ||
                   (a.has_default && !(a.default_value == b.default_value))) {
                 return false;
               }
             }
             return true;
           }();
  }

 private:
  std::string name_;
  std::int32_t version_ = 1;
  std::vector<ContractField> fields_;
};

struct TextResult {
  std::optional<std::string> text;
  std::optional<std::string> error;
  bool ok() const { return text.has_value(); }
};

struct Document {
  std::string contract_name;
  std::int32_t schema_version = 1;
  Value body = Value::object({});

  static Document make(const Contract& contract, Value body);
  static Document unchecked(std::string contract_name, std::int32_t version, Value body) {
    Document d;
    d.contract_name = std::move(contract_name);
    d.schema_version = version;
    d.body = std::move(body);
    return d;
  }

  const Value* get(std::string_view key) const { return body.find(key); }
  bool set(std::string key, Value value) { return body.set(std::move(key), std::move(value)); }
  bool erase(std::string_view key) { return body.erase(key); }

  Value to_value() const;
  TextResult to_json() const;
  bool operator==(const Document& other) const {
    return contract_name == other.contract_name &&
           schema_version == other.schema_version && body == other.body;
  }
  bool operator!=(const Document& other) const { return !(*this == other); }
};

struct DocumentParseResult {
  std::optional<Document> document;
  std::optional<std::string> error;
  bool ok() const { return document.has_value(); }
};

DocumentParseResult document_from_value(const Value& value);
DocumentParseResult document_from_json(std::string_view text);

enum class DeltaOpKind { Set, Erase };

struct DeltaOp {
  DeltaOpKind kind = DeltaOpKind::Set;
  std::string path;
  Value value;
  bool has_previous = false;
  Value previous;
};

struct DeltaError {
  std::string code;
  std::string message;
};

struct DeltaApplyResult {
  std::optional<Document> document;
  std::optional<DeltaError> error;
  bool ok() const { return document.has_value(); }
};

class Delta {
 public:
  Delta() = default;

  // Builds the patch turning "from" into "to". Both documents are
  // expected to share a contract; bodies are diffed key by key,
  // recursing into nested objects.
  static Delta diff(const Document& from, const Document& to);

  // Applies every op to a copy of base. Atomic: on the first failing
  // op (erase of a missing key, traversal through a non-object, empty
  // or malformed path) no document is returned.
  DeltaApplyResult apply(const Document& base) const;

  // The exact reverse patch (ops in reverse order, previous values
  // restored). For manually built ops without a captured previous
  // value, the inverse of a set is an erase and the inverse of an
  // erase is an erase (best effort, documented).
  Delta inverse() const;

  Delta& add_op(DeltaOp op);
  Delta& add_set(std::string path, Value value);
  Delta& add_erase(std::string path);

  const std::vector<DeltaOp>& ops() const { return ops_; }
  bool empty() const { return ops_.empty(); }

  Value to_value() const;
  TextResult to_json() const;
  bool operator==(const Delta& other) const {
    if (ops_.size() != other.ops_.size()) return false;
    for (std::size_t i = 0; i < ops_.size(); ++i) {
      const auto& a = ops_[i];
      const auto& b = other.ops_[i];
      if (a.kind != b.kind || a.path != b.path || !(a.value == b.value) ||
          a.has_previous != b.has_previous ||
          (a.has_previous && !(a.previous == b.previous))) {
        return false;
      }
    }
    return true;
  }

 private:
  std::vector<DeltaOp> ops_;
};

struct DeltaParseResult {
  std::optional<Delta> delta;
  std::optional<std::string> error;
  bool ok() const { return delta.has_value(); }
};

DeltaParseResult delta_from_value(const Value& value);
DeltaParseResult delta_from_json(std::string_view text);
DeltaParseResult delta_from_ops(std::vector<DeltaOp> ops);

}  // namespace zeta::framework

namespace zeta::framework::objects {

std::string canonical_string(const Value& value);
std::string hash_value(const Value& value);

using Versions = std::map<std::string, std::string>;
struct ContractSpec {
  std::string name, version;
  Value params, members;
  Versions accepts{};
};

struct EvolutionSpec {
  std::string version;
  std::optional<Value> params{}, members{};
  Versions accepts{};
  std::optional<std::string> name{};
};

struct ContractError : std::runtime_error {
  explicit ContractError(std::string code) : std::runtime_error(code), reason(std::move(code)) {}
  const std::string kind = "FAILED";
  const std::string reason;
};

// Copies retain the same unforgeable, immutable definition.
class Contract {
 public:
  Contract() = default;
  const std::string& name() const { return spec().name; }
  const std::string& version() const { return spec().version; }
  const Value& params() const { return spec().params; }
  const Value& members() const { return spec().members; }
  const Versions& accepts() const { return spec().accepts; }
  const std::string& fingerprint() const;

 private:
  struct Definition { ContractSpec spec; std::string fingerprint; };
  std::shared_ptr<const Definition> definition_;
  const ContractSpec& spec() const;
  friend Contract define_contract(ContractSpec);
  friend bool is_contract(const Contract&);
};

std::string compute_fingerprint(const ContractSpec& spec);
Contract define_contract(ContractSpec spec);
bool is_contract(const Contract& contract);
void assert_contract(const Contract& contract);
void assert_fingerprint(const Contract& contract, std::string_view expected);
std::string accept_version(const Contract& contract, const std::string& offered);
Contract evolve_contract(const Contract& from, const EvolutionSpec& spec);

using PathSegment = std::variant<std::string, std::int64_t>;
using Path = std::vector<PathSegment>;
struct DeltaOp {
  char kind;  // s = set, d = delete, r = replace root
  Path path;
  Value value;
};

class Tracker {
 public:
  void set(Path path, Value value);
  void erase(Path path);
  void replace_root(Value value);
  std::size_t changes() const { return ops_.size(); }
  const std::string& base_fingerprint() const { return fingerprint_; }
  const std::vector<DeltaOp>& ops() const { return ops_; }
 private:
  explicit Tracker(const Value& base) : fingerprint_(hash_value(base)) {}
  std::string fingerprint_;
  std::vector<DeltaOp> ops_;
  friend Tracker track(const Value&);
};

using Generation = std::optional<std::uint64_t>;
class Delta;
class PendingDelta {
 public:
  PendingDelta() = default;
  bool stale() const;
  std::uint64_t id() const;
  const std::string& base_fingerprint() const;
  const std::vector<DeltaOp>& ops() const;
 private:
  struct Snapshot;
  std::shared_ptr<Snapshot> data_;
  const Snapshot& snapshot() const;
  friend PendingDelta prepare(const Tracker&);
  friend Delta adopt(const PendingDelta&, Generation);
};

class Delta {
 public:
  Delta() = default;
  std::uint64_t seq() const { return seq_; }
  Generation generation() const { return generation_; }
  const std::string& base_fingerprint() const { return pending_.base_fingerprint(); }
  const std::vector<DeltaOp>& ops() const { return pending_.ops(); }
 private:
  PendingDelta pending_;
  std::uint64_t seq_ = 0;
  Generation generation_;
  friend Delta adopt(const PendingDelta&, Generation);
};

Tracker track(const Value& base);
PendingDelta prepare(const Tracker& tracker);
Delta adopt(const PendingDelta& pending, Generation generation = {});
Value apply_immutable(Value root, const Delta& delta);

struct StaleDeltaError : std::runtime_error {
  explicit StaleDeltaError(std::string code) : std::runtime_error(code), reason(std::move(code)) {}
  const std::string kind = "STALE";
  const std::string reason;
};

struct BaselineOptions {
  std::uint64_t seq = 0;
  Generation generation{};
};

class Baseline {
 public:
  const Value& value() const { return value_; }
  const std::string& fingerprint() const { return fingerprint_; }
  std::uint64_t seq() const { return options_.seq; }
  Generation generation() const { return options_.generation; }
  Baseline apply(const Delta&, Generation expected = {}) const;
 private:
  Baseline(Value value, BaselineOptions options)
      : value_(std::move(value)), fingerprint_(hash_value(value_)), options_(options) {}
  Value value_;
  std::string fingerprint_;
  BaselineOptions options_;
  friend Baseline baseline(Value, BaselineOptions);
};

Baseline baseline(Value value, BaselineOptions options = {});

}  // namespace zeta::framework::objects