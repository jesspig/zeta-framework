#include "zeta/framework/objects.hpp"

#include <utility>

#include "zeta/runtime/json.hpp"

namespace zeta::framework {
namespace {

std::vector<std::string> split_path(const std::string& path) {
  std::vector<std::string> parts;
  std::string cur;
  for (char c : path) {
    if (c == '.') {
      parts.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  parts.push_back(cur);
  return parts;
}

Value* find_mut(Value* obj, const std::string& key) {
  auto* members = obj->as_object_mut();
  if (members == nullptr) return nullptr;
  for (auto& kv : *members) {
    if (kv.first == key) return &kv.second;
  }
  return nullptr;
}

bool path_well_formed(const std::string& path) {
  if (path.empty()) return false;
  for (const auto& part : split_path(path)) {
    if (part.empty()) return false;
  }
  return true;
}

std::string join_path(const std::string& prefix, const std::string& key) {
  return prefix.empty() ? key : prefix + "." + key;
}

void diff_values(const std::string& path, const Value& from, const Value& to,
                 std::vector<DeltaOp>& ops) {
  if (from == to) return;
  const auto* from_obj = from.as_object();
  const auto* to_obj = to.as_object();
  if (from_obj != nullptr && to_obj != nullptr) {
    for (const auto& kv : *from_obj) {
      const Value* in_to = to.find(kv.first);
      if (in_to == nullptr) {
        DeltaOp op;
        op.kind = DeltaOpKind::Erase;
        op.path = join_path(path, kv.first);
        op.has_previous = true;
        op.previous = kv.second;
        ops.push_back(std::move(op));
      }
    }
    for (const auto& kv : *to_obj) {
      const Value* in_from = from.find(kv.first);
      const std::string child = join_path(path, kv.first);
      if (in_from == nullptr) {
        DeltaOp op;
        op.kind = DeltaOpKind::Set;
        op.path = child;
        op.value = kv.second;
        ops.push_back(std::move(op));
      } else {
        diff_values(child, *in_from, kv.second, ops);
      }
    }
    return;
  }
  DeltaOp op;
  op.kind = DeltaOpKind::Set;
  op.path = path;
  op.value = to;
  op.has_previous = true;
  op.previous = from;
  ops.push_back(std::move(op));
}

bool apply_set(Value& root, const std::string& path, const Value& value,
               std::string& err) {
  const auto parts = split_path(path);
  Value* cur = &root;
  for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
    Value* next = find_mut(cur, parts[i]);
    if (next == nullptr) {
      if (!cur->set(parts[i], Value::object({}))) {
        err = "cannot create intermediate object at " + path;
        return false;
      }
      next = find_mut(cur, parts[i]);
    }
    if (!next->is_object()) {
      err = "path traverses non-object at " + path;
      return false;
    }
    cur = next;
  }
  if (!cur->set(parts.back(), value)) {
    err = "cannot set value at " + path;
    return false;
  }
  return true;
}

bool apply_erase(Value& root, const std::string& path, std::string& err) {
  const auto parts = split_path(path);
  Value* cur = &root;
  for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
    Value* next = find_mut(cur, parts[i]);
    if (next == nullptr || !next->is_object()) {
      err = "erase path missing at " + path;
      return false;
    }
    cur = next;
  }
  if (!cur->erase(parts.back())) {
    err = "erase target missing at " + path;
    return false;
  }
  return true;
}

std::optional<std::int64_t> as_i64_value(const Value* v) {
  if (v == nullptr) return std::nullopt;
  return v->as_i64();
}

}  // namespace

const char* field_type_name(FieldType type) {
  switch (type) {
    case FieldType::Any: return "any";
    case FieldType::Null: return "null";
    case FieldType::Bool: return "bool";
    case FieldType::I64: return "i64";
    case FieldType::U64: return "u64";
    case FieldType::F64: return "f64";
    case FieldType::String: return "string";
    case FieldType::Bytes: return "bytes";
    case FieldType::Array: return "array";
    case FieldType::Object: return "object";
  }
  return "unknown";
}

bool value_matches(FieldType type, const Value& value) {
  switch (type) {
    case FieldType::Any: return true;
    case FieldType::Null: return value.is_null();
    case FieldType::Bool: return value.is_bool();
    case FieldType::I64: return value.is_i64();
    case FieldType::U64: return value.is_u64();
    case FieldType::F64: return value.is_f64();
    case FieldType::String: return value.is_string();
    case FieldType::Bytes: return value.is_bytes();
    case FieldType::Array: return value.is_array();
    case FieldType::Object: return value.is_object();
  }
  return false;
}

Contract::Contract(std::string name, std::int32_t version)
    : name_(std::move(name)), version_(version) {}

Contract& Contract::field(std::string name, FieldType type, bool required) {
  for (auto& f : fields_) {
    if (f.name == name) {
      f.type = type;
      f.required = required;
      f.has_default = false;
      f.default_value = Value{};
      return *this;
    }
  }
  ContractField f;
  f.name = std::move(name);
  f.type = type;
  f.required = required;
  fields_.push_back(std::move(f));
  return *this;
}

Contract& Contract::field_with_default(std::string name, FieldType type,
                                       Value default_value) {
  for (auto& f : fields_) {
    if (f.name == name) {
      f.type = type;
      f.required = false;
      f.has_default = true;
      f.default_value = std::move(default_value);
      return *this;
    }
  }
  ContractField f;
  f.name = std::move(name);
  f.type = type;
  f.required = false;
  f.has_default = true;
  f.default_value = std::move(default_value);
  fields_.push_back(std::move(f));
  return *this;
}

ValidationResult Contract::validate(const Value& body) const {
  ValidationResult result;
  if (!body.is_object()) {
    result.errors.push_back(
        FieldError{"", "not-object", "document body must be an object"});
    return result;
  }
  for (const auto& f : fields_) {
    const Value* v = body.find(f.name);
    if (v == nullptr) {
      if (f.required && !f.has_default) {
        result.errors.push_back(
            FieldError{f.name, "missing-required",
                       "required field is missing: " + f.name});
      }
      continue;
    }
    if (!value_matches(f.type, *v)) {
      result.errors.push_back(FieldError{
          f.name, "type-mismatch",
          "field " + f.name + " expects " + field_type_name(f.type) +
              " but got " + runtime::value_type_name(v->type())});
    }
  }
  return result;
}

Value Contract::apply_defaults(Value body) const {
  if (!body.is_object()) return body;
  for (const auto& f : fields_) {
    if (f.has_default && body.find(f.name) == nullptr) {
      body.set(f.name, f.default_value);
    }
  }
  return body;
}

Document Document::make(const Contract& contract, Value body) {
  Document d;
  d.contract_name = contract.name();
  d.schema_version = contract.version();
  d.body = contract.apply_defaults(std::move(body));
  return d;
}

Value Document::to_value() const {
  return Value::object({
      {"contract", Value::string(contract_name)},
      {"schema_version", Value::i64(schema_version)},
      {"body", body},
  });
}

TextResult Document::to_json() const {
  auto r = runtime::serialize_json(to_value());
  if (r.ok()) return TextResult{*r.text, std::nullopt};
  return TextResult{std::nullopt,
                    r.error ? r.error->message : std::string("serialize failed")};
}

DocumentParseResult document_from_value(const Value& value) {
  if (!value.is_object()) {
    return DocumentParseResult{std::nullopt, std::string("document must be an object")};
  }
  const Value* contract = value.find("contract");
  const Value* version = value.find("schema_version");
  const Value* body = value.find("body");
  if (contract == nullptr || !contract->is_string()) {
    return DocumentParseResult{std::nullopt, std::string("document.contract must be a string")};
  }
  auto ver = as_i64_value(version);
  if (!ver.has_value()) {
    return DocumentParseResult{std::nullopt,
                               std::string("document.schema_version must be an integer")};
  }
  if (body == nullptr || !body->is_object()) {
    return DocumentParseResult{std::nullopt, std::string("document.body must be an object")};
  }
  return DocumentParseResult{
      Document::unchecked(*contract->as_string(),
                          static_cast<std::int32_t>(*ver), *body),
      std::nullopt};
}

DocumentParseResult document_from_json(std::string_view text) {
  auto parsed = runtime::parse_json(text);
  if (!parsed.ok()) {
    return DocumentParseResult{
        std::nullopt,
        parsed.error ? parsed.error->message : std::string("parse failed")};
  }
  return document_from_value(*parsed.value);
}

Delta Delta::diff(const Document& from, const Document& to) {
  Delta d;
  if (from.body.is_object() && to.body.is_object()) {
    std::vector<DeltaOp> ops;
    diff_values("", from.body, to.body, ops);
    d.ops_ = std::move(ops);
  } else if (!(from.body == to.body)) {
    DeltaOp op;
    op.kind = DeltaOpKind::Set;
    op.path = "";
    op.value = to.body;
    op.has_previous = true;
    op.previous = from.body;
    d.ops_.push_back(std::move(op));
  }
  return d;
}

DeltaApplyResult Delta::apply(const Document& base) const {
  Document out = base;
  for (const auto& op : ops_) {
    if (!path_well_formed(op.path)) {
      if (op.path.empty() && op.kind == DeltaOpKind::Set) {
        out.body = op.value;
        continue;
      }
      return DeltaApplyResult{
          std::nullopt,
          DeltaError{"delta-bad-path", "malformed delta path: " + op.path}};
    }
    std::string err;
    const bool success = (op.kind == DeltaOpKind::Set)
                             ? apply_set(out.body, op.path, op.value, err)
                             : apply_erase(out.body, op.path, err);
    if (!success) {
      return DeltaApplyResult{
          std::nullopt,
          DeltaError{op.kind == DeltaOpKind::Erase ? "delta-erase-missing"
                                                   : "delta-not-object",
                     err}};
    }
  }
  return DeltaApplyResult{out, std::nullopt};
}

Delta Delta::inverse() const {
  Delta inv;
  for (auto it = ops_.rbegin(); it != ops_.rend(); ++it) {
    DeltaOp op;
    if (it->kind == DeltaOpKind::Set) {
      if (it->has_previous) {
        op.kind = DeltaOpKind::Set;
        op.path = it->path;
        op.value = it->previous;
        op.has_previous = true;
        op.previous = it->value;
      } else {
        // Carries the set value as previous so the inverse of this
        // erase restores it (involution for diff-generated ops).
        op.kind = DeltaOpKind::Erase;
        op.path = it->path;
        op.has_previous = true;
        op.previous = it->value;
      }
    } else {
      op.kind = DeltaOpKind::Set;
      op.path = it->path;
      if (it->has_previous) {
        op.value = it->previous;
      }
    }
    inv.ops_.push_back(std::move(op));
  }
  return inv;
}

Delta& Delta::add_op(DeltaOp op) {
  ops_.push_back(std::move(op));
  return *this;
}

Delta& Delta::add_set(std::string path, Value value) {
  DeltaOp op;
  op.kind = DeltaOpKind::Set;
  op.path = std::move(path);
  op.value = std::move(value);
  ops_.push_back(std::move(op));
  return *this;
}

Delta& Delta::add_erase(std::string path) {
  DeltaOp op;
  op.kind = DeltaOpKind::Erase;
  op.path = std::move(path);
  ops_.push_back(std::move(op));
  return *this;
}

Value Delta::to_value() const {
  Value::Array arr;
  for (const auto& op : ops_) {
    Value::Object obj;
    obj.emplace_back("kind", Value::string(op.kind == DeltaOpKind::Set ? "set" : "erase"));
    obj.emplace_back("path", Value::string(op.path));
    if (op.has_previous) {
      obj.emplace_back("has_previous", Value::boolean(true));
      obj.emplace_back("previous", op.previous);
    } else {
      obj.emplace_back("has_previous", Value::boolean(false));
    }
    if (op.kind == DeltaOpKind::Set) {
      obj.emplace_back("value", op.value);
    }
    arr.push_back(Value::object(std::move(obj)));
  }
  return Value::object({{"ops", Value::array(std::move(arr))}});
}

TextResult Delta::to_json() const {
  auto r = runtime::serialize_json(to_value());
  if (r.ok()) return TextResult{*r.text, std::nullopt};
  return TextResult{std::nullopt,
                    r.error ? r.error->message : std::string("serialize failed")};
}

DeltaParseResult delta_from_ops(std::vector<DeltaOp> ops) {
  for (const auto& op : ops) {
    if (op.kind == DeltaOpKind::Set && op.path.empty()) {
      continue;
    }
    if (!path_well_formed(op.path)) {
      return DeltaParseResult{std::nullopt, std::string("malformed delta path: ") + op.path};
    }
  }
  Delta d;
  for (auto& op : ops) d.add_op(std::move(op));
  return DeltaParseResult{d, std::nullopt};
}

DeltaParseResult delta_from_value(const Value& value) {
  if (!value.is_object()) {
    return DeltaParseResult{std::nullopt, std::string("delta must be an object")};
  }
  const Value* ops = value.find("ops");
  if (ops == nullptr || !ops->is_array()) {
    return DeltaParseResult{std::nullopt, std::string("delta.ops must be an array")};
  }
  std::vector<DeltaOp> out;
  for (const auto& item : *ops->as_array()) {
    if (!item.is_object()) {
      return DeltaParseResult{std::nullopt, std::string("delta op must be an object")};
    }
    const Value* kind = item.find("kind");
    const Value* path = item.find("path");
    if (kind == nullptr || !kind->is_string() || path == nullptr ||
        !path->is_string()) {
      return DeltaParseResult{std::nullopt,
                              std::string("delta op needs string kind and path")};
    }
    DeltaOp op;
    const std::string k = *kind->as_string();
    if (k == "set") {
      op.kind = DeltaOpKind::Set;
      const Value* v = item.find("value");
      if (v == nullptr) {
        return DeltaParseResult{std::nullopt, std::string("set op needs value")};
      }
      op.value = *v;
    } else if (k == "erase") {
      op.kind = DeltaOpKind::Erase;
    } else {
      return DeltaParseResult{std::nullopt, std::string("unknown delta op kind: ") + k};
    }
    op.path = *path->as_string();
    const Value* has_prev = item.find("has_previous");
    if (has_prev != nullptr && has_prev->is_bool() && *has_prev->as_bool()) {
      const Value* prev = item.find("previous");
      if (prev == nullptr) {
        return DeltaParseResult{std::nullopt,
                                std::string("delta op with has_previous needs previous")};
      }
      op.has_previous = true;
      op.previous = *prev;
    }
    out.push_back(std::move(op));
  }
  return delta_from_ops(std::move(out));
}

DeltaParseResult delta_from_json(std::string_view text) {
  auto parsed = runtime::parse_json(text);
  if (!parsed.ok()) {
    return DeltaParseResult{
        std::nullopt,
        parsed.error ? parsed.error->message : std::string("parse failed")};
  }
  return delta_from_value(*parsed.value);
}

}  // namespace zeta::framework