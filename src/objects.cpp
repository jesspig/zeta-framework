#include "zeta/framework/objects.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <atomic>
#include <mutex>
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

namespace zeta::framework::objects {

namespace {
// ECMAScript sorts strings and hashes text by UTF-16 code units.
std::u16string utf16(std::string_view text) {
  std::u16string out;
  for (std::size_t i = 0; i < text.size();) {
    unsigned c = static_cast<unsigned char>(text[i++]);
    if (c < 128) { out.push_back(c); continue; }
    int count = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
    if (c < 0xc2 || c > 0xf4) throw std::invalid_argument("INVALID_UTF8");
    c &= 0x3f >> count;
    while (count--) {
      if (i == text.size() || (text[i] & 0xc0) != 0x80) throw std::invalid_argument("INVALID_UTF8");
      c = (c << 6) | (text[i++] & 63);
    }
    if (c >= 0x10000) {
      c -= 0x10000;
      out.push_back(0xd800 + (c >> 10));
      c = 0xdc00 + (c & 1023);
    }
    out.push_back(c);
  }
  return out;
}

std::string number_text(double n) {
  if (!std::isfinite(n)) return "null";
  if (n == 0) return "0";
  char buf[64];
  auto end = std::to_chars(buf, buf + sizeof(buf), n, std::chars_format::scientific).ptr;
  std::string s(buf, end);
  auto e = s.find('e');
  int exp = std::stoi(s.substr(e + 1));
  s.resize(e);
  if (exp < -6 || exp >= 21) return s + (exp < 0 ? "e" : "e+") + std::to_string(exp);
  std::string sign = n < 0 ? "-" : "";
  s.erase(0, sign.size());
  if (s.size() > 1) s.erase(1, 1);
  if (exp < 0) return sign + "0." + std::string(-exp - 1, '0') + s;
  auto point = static_cast<std::size_t>(exp + 1);
  if (point < s.size()) s.insert(point, ".");
  else s.resize(point, '0');
  return sign + s;
}
}  // namespace

std::string canonical_string(const Value& v) {
  if (auto obj = v.as_object()) {
    std::map<std::u16string, const Value::Object::value_type*> keys;
    for (auto& item : *obj) keys[utf16(item.first)] = &item;
    std::string out = "{";
    for (auto& [_, item] : keys) {
      if (out.size() > 1) out += ",";
      out += canonical_string(Value::string(item->first)) + ":" + canonical_string(item->second);
    }
    return out + "}";
  }
  if (auto arr = v.as_array()) {
    std::string out = "[";
    for (auto& item : *arr) {
      if (out.size() > 1) out += ",";
      out += canonical_string(item);
    }
    return out + "]";
  }
  if (auto d = v.as_f64()) return number_text(*d);
  if (auto i = v.as_i64()) return number_text(static_cast<double>(*i));
  if (auto u = v.as_u64()) return number_text(static_cast<double>(*u));
  auto text = runtime::serialize_json(v);
  if (!text.ok()) throw std::invalid_argument("INVALID_JSON");
  return *text.text;
}

std::string hash_value(const Value& value) {
  std::uint32_t hash = 0x811c9dc5;
  for (auto unit : utf16(canonical_string(value))) hash = (hash ^ unit) * 0x01000193u;
  char hex[9];
  std::snprintf(hex, sizeof(hex), "%08x", static_cast<unsigned>(hash));
  return hex;
}

std::string compute_fingerprint(const ContractSpec& s) {
  return hash_value(Value::object({{"name", Value::string(s.name)}, {"version", Value::string(s.version)},
                                   {"params", s.params}, {"members", s.members}}));
}

Contract define_contract(ContractSpec spec) {
  auto fingerprint = compute_fingerprint(spec);
  Contract c;
  c.definition_ = std::make_shared<const Contract::Definition>(std::move(spec), std::move(fingerprint));
  return c;
}

bool is_contract(const Contract& c) { return c.definition_ != nullptr; }

void assert_contract(const Contract& c) {
  if (!is_contract(c)) throw ContractError("FORGED_CONTRACT");
}

const ContractSpec& Contract::spec() const {
  assert_contract(*this);
  return definition_->spec;
}

const std::string& Contract::fingerprint() const {
  assert_contract(*this);
  return definition_->fingerprint;
}

void assert_fingerprint(const Contract& c, std::string_view expected) {
  if (c.fingerprint() != expected) throw ContractError("FINGERPRINT_MISMATCH");
}

std::string accept_version(const Contract& c, const std::string& offered) {
  auto it = c.accepts().find(offered);
  if (offered == c.version() || (it != c.accepts().end() && it->second == c.version())) return c.version();
  throw ContractError("VERSION_MISMATCH");
}

Contract evolve_contract(const Contract& from, const EvolutionSpec& s) {
  assert_contract(from);
  if (s.version.empty()) throw ContractError("VERSION_MISMATCH");
  auto versions = from.accepts();
  for (auto& [_, target] : versions) if (target == from.version()) target = s.version;
  versions[from.version()] = s.version;
  for (auto& [key, target] : s.accepts) versions[key] = target;
  return define_contract({s.name.value_or(from.name()), s.version, s.params.value_or(from.params()),
                          s.members.value_or(from.members()), std::move(versions)});
}

namespace {
void check_path(const Path& path) {
  for (auto& part : path) {
    auto key = std::get_if<std::string>(&part);
    if (key && (*key == "constructor" || *key == "prototype" || *key == "__proto__"))
      throw std::runtime_error("UNSAFE_PATH");
  }
}

void apply_op(Value& root, const DeltaOp& op) {
  Value* node = &root;
  for (auto& part : op.path) {
    const bool last = &part == &op.path.back();
    const auto* name = std::get_if<std::string>(&part);
    std::string key = name ? *name : std::to_string(std::get<std::int64_t>(part));
    if (auto array = node->as_array_mut()) {
      std::int64_t index = 0;
      auto end = key.data() + key.size();
      auto parsed = std::from_chars(key.data(), end, index);
      if (last && op.kind == 'd') {
        if (parsed.ec != std::errc{} || parsed.ptr != end) index = 0;
        if (index < 0) index = std::max<std::int64_t>(0, index + static_cast<std::int64_t>(array->size()));
        if (static_cast<std::size_t>(index) < array->size()) array->erase(array->begin() + index);
        return;
      }
      if (parsed.ec != std::errc{} || index < 0 || key != std::to_string(index))
        throw std::runtime_error("INVALID_ARRAY_INDEX");
      auto pos = static_cast<std::size_t>(index);
      if (pos >= array->size()) {
        // Bound allocation for sparse, untrusted paths in the dense Value representation.
        if (pos - array->size() > 1000000) throw std::runtime_error("INVALID_ARRAY_INDEX");
        array->resize(pos + 1);
      }
      node = &(*array)[pos];
    } else {
      if (!node->is_object()) *node = Value::object({});
      if (last && op.kind == 'd') { node->erase(key); return; }
      if (!node->find(key)) node->set(key, {});
      node = find_mut(node, key);
    }
  }
  *node = op.value;
}

std::mutex pending_mutex;
}  // namespace

Tracker track(const Value& base) { return Tracker(base); }

void Tracker::set(Path path, Value value) {
  check_path(path);
  ops_.push_back({'s', std::move(path), std::move(value)});
}

void Tracker::erase(Path path) {
  check_path(path);
  ops_.push_back({'d', std::move(path), {}});
}

void Tracker::replace_root(Value value) { ops_.push_back({'r', {}, std::move(value)}); }

struct PendingDelta::Snapshot {
  std::uint64_t id;
  std::string fingerprint;
  std::vector<DeltaOp> ops;
  std::atomic_bool stale{false};
  static inline std::vector<std::weak_ptr<Snapshot>> pending;
};

const PendingDelta::Snapshot& PendingDelta::snapshot() const {
  if (!data_) throw std::runtime_error("INVALID_PENDING_DELTA");
  return *data_;
}

std::uint64_t PendingDelta::id() const { return snapshot().id; }
bool PendingDelta::stale() const { return snapshot().stale; }
const std::string& PendingDelta::base_fingerprint() const { return snapshot().fingerprint; }
const std::vector<DeltaOp>& PendingDelta::ops() const { return snapshot().ops; }

PendingDelta prepare(const Tracker& tracker) {
  static std::uint64_t next_id = 0;
  PendingDelta p;
  p.data_ = std::make_shared<PendingDelta::Snapshot>();
  p.data_->ops = tracker.ops();
  p.data_->fingerprint = tracker.base_fingerprint();
  std::lock_guard lock(pending_mutex);
  p.data_->id = ++next_id;
  auto& all = PendingDelta::Snapshot::pending;
  std::erase_if(all, [](auto& ref) { return ref.expired(); });
  all.push_back(p.data_);
  return p;
}

Delta adopt(const PendingDelta& p, Generation generation) {
  static std::uint64_t seq = 0;
  auto& fingerprint = p.base_fingerprint();
  std::lock_guard lock(pending_mutex);
  for (auto& weak : PendingDelta::Snapshot::pending) {
    if (auto other = weak.lock(); other && other != p.data_ && other->fingerprint == fingerprint)
      other->stale = true;
  }
  Delta delta;
  delta.pending_ = p;
  delta.generation_ = generation;
  delta.seq_ = ++seq;
  return delta;
}

Value apply_immutable(Value root, const Delta& delta) {
  if (!delta.seq()) throw std::runtime_error("INVALID_DELTA");
  for (auto& op : delta.ops()) apply_op(root, op);
  return root;
}

Baseline baseline(Value value, BaselineOptions options) { return Baseline(std::move(value), options); }

Baseline Baseline::apply(const Delta& d, Generation expected) const {
  if (!d.seq()) throw std::runtime_error("INVALID_DELTA");
  if (d.seq() <= seq()) throw StaleDeltaError("SEQ");
  if (d.base_fingerprint() != fingerprint_) throw StaleDeltaError("FINGERPRINT");
  if (!expected) expected = generation();
  if (expected && d.generation() != expected) throw StaleDeltaError("GENERATION");
  return baseline(apply_immutable(value_, d), {d.seq(), generation()});
}

}  // namespace zeta::framework::objects