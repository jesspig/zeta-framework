#include "test_framework.hpp"

#include "zeta/framework/objects.hpp"

using namespace zeta::framework;

namespace {

Contract sample_contract() {
  Contract c("note", 2);
  c.field("title", FieldType::String, true);
  c.field("count", FieldType::I64, false);
  c.field_with_default("tags", FieldType::Array, Value::array({}));
  c.field_with_default("pinned", FieldType::Bool, Value::boolean(false));
  c.field("meta", FieldType::Object, false);
  return c;
}

Value sample_body() {
  return Value::object({
      {"title", Value::string("hello")},
      {"count", Value::i64(3)},
      {"meta", Value::object({{"views", Value::i64(10)},
                              {"flags", Value::array({Value::string("a")})}})},
  });
}

}  // namespace

int main() {
  // Field type matching table.
  CHECK(value_matches(FieldType::Any, Value::null()));
  CHECK(value_matches(FieldType::Null, Value::null()));
  CHECK(value_matches(FieldType::Bool, Value::boolean(true)));
  CHECK(value_matches(FieldType::I64, Value::i64(-1)));
  CHECK(value_matches(FieldType::I64, Value::u64(1)));
  CHECK(!value_matches(FieldType::U64, Value::u64(1)));
  CHECK(value_matches(FieldType::U64, Value::u64(UINT64_MAX)));
  CHECK(!value_matches(FieldType::I64, Value::u64(UINT64_MAX)));
  CHECK(value_matches(FieldType::F64, Value::f64(1.5)));
  CHECK(!value_matches(FieldType::F64, Value::i64(1)));
  CHECK(value_matches(FieldType::String, Value::string("x")));
  CHECK(value_matches(FieldType::Bytes, Value::bytes("xy")));
  CHECK(value_matches(FieldType::Array, Value::array({})));
  CHECK(value_matches(FieldType::Object, Value::object({})));
  CHECK(!value_matches(FieldType::String, Value::i64(1)));

  Contract contract = sample_contract();
  CHECK_EQ(contract.name(), std::string("note"));
  CHECK_EQ(contract.version(), 2);

  // Validation: satisfied body (defaults satisfy their fields).
  CHECK(contract.validate(sample_body()).ok());

  // Missing required field.
  {
    auto body = sample_body();
    body.erase("title");
    auto r = contract.validate(body);
    CHECK(!r.ok());
    CHECK_EQ(r.errors.size(), std::size_t{1});
    if (!r.errors.empty()) {
      CHECK_EQ(r.errors[0].field, std::string("title"));
      CHECK_EQ(r.errors[0].code, std::string("missing-required"));
    }
  }

  // Type mismatch.
  {
    auto body = sample_body();
    body.set("count", Value::string("three"));
    auto r = contract.validate(body);
    CHECK(!r.ok());
    CHECK_EQ(r.errors.size(), std::size_t{1});
    if (!r.errors.empty()) CHECK_EQ(r.errors[0].code, std::string("type-mismatch"));
  }

  // Non-object body and unknown fields.
  CHECK(!contract.validate(Value::array({})).ok());
  {
    auto body = sample_body();
    body.set("extra_unknown", Value::i64(9));
    CHECK(contract.validate(body).ok());
  }

  // Defaults fill only missing fields.
  {
    auto filled = contract.apply_defaults(sample_body());
    CHECK(filled.find("tags") != nullptr);
    CHECK(filled.find("pinned") != nullptr);
    auto body2 = sample_body();
    body2.set("tags", Value::array({Value::string("t")}));
    auto filled2 = contract.apply_defaults(body2);
    CHECK_EQ(filled2.find("tags")->size(), std::size_t{1});
  }

  // Document::make stamps contract identity and applies defaults.
  Document doc = Document::make(contract, sample_body());
  CHECK_EQ(doc.contract_name, std::string("note"));
  CHECK_EQ(doc.schema_version, 2);
  CHECK(doc.get("tags") != nullptr);
  CHECK(doc.get("missing") == nullptr);

  // JSON round-trip preserves the document exactly.
  {
    auto text = doc.to_json();
    CHECK(text.ok());
    auto back = document_from_json(*text.text);
    CHECK(back.ok());
    if (back.ok()) CHECK(*back.document == doc);
  }

  // document_from_value rejects malformed shapes.
  CHECK(!document_from_value(Value::i64(1)).ok());
  CHECK(!document_from_value(Value::object({{"contract", Value::i64(1)}})).ok());
  CHECK(!document_from_value(Value::object({
                               {"contract", Value::string("x")},
                               {"schema_version", Value::string("1")},
                               {"body", Value::object({})}}))
            .ok());
  CHECK(!document_from_value(Value::object({
                               {"contract", Value::string("x")},
                               {"schema_version", Value::i64(1)},
                               {"body", Value::array({})}}))
            .ok());
  CHECK(!document_from_json("{not json").ok());

  // Delta: nested change, addition and erase in one patch.
  Document changed = doc;
  changed.set("count", Value::i64(4));
  changed.set("new_field", Value::string("n"));
  changed.erase("pinned");
  {
    Value* meta = nullptr;
    for (auto& kv : *changed.body.as_object_mut()) {
      if (kv.first == "meta") meta = &kv.second;
    }
    CHECK(meta != nullptr);
    if (meta != nullptr) {
      meta->set("views", Value::i64(11));
      meta->set("owner", Value::string("zeta"));
    }
  }
  Delta delta = Delta::diff(doc, changed);
  CHECK(!delta.empty());
  {
    auto applied = delta.apply(doc);
    CHECK(applied.ok());
    if (applied.ok()) CHECK(*applied.document == changed);
  }
  // Inverse restores the original exactly.
  {
    auto restored = delta.inverse().apply(changed);
    CHECK(restored.ok());
    if (restored.ok()) CHECK(*restored.document == doc);
    // Behavior of the double inverse (previous of erase is not kept
    // by the first inverse, so this asserts behavior, not op equality).
    auto again = delta.inverse().inverse().apply(doc);
    CHECK(again.ok());
    if (again.ok()) CHECK(*again.document == changed);
  }

  // Equal documents produce an empty delta.
  CHECK(Delta::diff(doc, doc).empty());

  // Array replacement and leaf type change.
  {
    Document other = doc;
    other.set("tags", Value::array({Value::string("x"), Value::string("y")}));
    other.set("count", Value::string("now-a-string"));
    Delta d = Delta::diff(doc, other);
    auto applied = d.apply(doc);
    CHECK(applied.ok());
    if (applied.ok()) CHECK(*applied.document == other);
    auto restored = d.inverse().apply(other);
    CHECK(restored.ok());
    if (restored.ok()) CHECK(*restored.document == doc);
  }

  // Manual delta: set creates intermediate objects.
  {
    Delta manual;
    manual.add_set("fresh.deep.value", Value::i64(7));
    auto applied = manual.apply(doc);
    CHECK(applied.ok());
    if (applied.ok()) {
      const Value* fresh = applied.document->get("fresh");
      CHECK(fresh != nullptr);
      if (fresh != nullptr) {
        const Value* deep = fresh->find("deep");
        CHECK(deep != nullptr);
        if (deep != nullptr) CHECK_EQ(deep->find("value")->as_i64(), std::optional<std::int64_t>(7));
      }
      // Inverse of a manual set without previous is an erase of
      // the leaf; empty intermediate objects created by the manual
      // set are left behind (exactness is guaranteed for
      // diff-generated deltas, manual ops are best effort).
      auto undone = manual.inverse().apply(*applied.document);
      CHECK(undone.ok());
      if (undone.ok()) {
        const Value* fresh2 = undone.document->get("fresh");
        CHECK(fresh2 != nullptr);
        if (fresh2 != nullptr) {
          const Value* deep2 = fresh2->find("deep");
          CHECK(deep2 != nullptr);
          if (deep2 != nullptr) CHECK(deep2->find("value") == nullptr);
        }
      }
    }
  }

  // Manual delta failures are atomic errors, never partial documents.
  {
    Delta bad;
    bad.add_erase("no_such_key");
    auto r = bad.apply(doc);
    CHECK(!r.ok());
    CHECK(!r.document.has_value());

    Delta through_scalar;
    through_scalar.add_set("count.deeper", Value::i64(1));
    CHECK(!through_scalar.apply(doc).ok());

    Delta malformed;
    malformed.add_set("a..b", Value::i64(1));
    CHECK(!malformed.apply(doc).ok());

    Delta empty_path;
    empty_path.add_set("", Value::i64(1));
    // Empty path is the whole-body set only for diff-generated ops;
    // manual empty paths follow the same rule and still succeed.
    auto whole = empty_path.apply(doc);
    CHECK(whole.ok());
    if (whole.ok()) CHECK(!whole.document->body.is_object());
  }

  // Delta JSON round-trip preserves ops including previous values.
  {
    auto text = delta.to_json();
    CHECK(text.ok());
    auto back = delta_from_json(*text.text);
    CHECK(back.ok());
    if (back.ok()) {
      CHECK(*back.delta == delta);
      auto applied = back.delta->apply(doc);
      CHECK(applied.ok());
      if (applied.ok()) CHECK(*applied.document == changed);
    }
  }
  CHECK(!delta_from_json("{}").ok());
  CHECK(!delta_from_json("{oops").ok());
  {
    Value bogus_op = Value::object({
        {"kind", Value::string("bogus")},
        {"path", Value::string("a")}});
    Value bogus = Value::object(
        {{"ops", Value::array({bogus_op})}});
    CHECK(!delta_from_value(bogus).ok());
  }

  // Contract equality and builder replacement of a field.
  {
    Contract same = sample_contract();
    CHECK(contract == same);
    same.field("count", FieldType::String, true);
    CHECK(!(contract == same));
  }

  {
    auto c = objects::define_contract({"example.greeter", "2.0",
        Value::object({{"level", Value::i64(1)}, {"language", Value::string("zh")}}),
        Value::object({{"greet", Value::string("method")}}), {{"1.0", "2.0"}}});
    CHECK_EQ(c.fingerprint(), "4d71798e");
    CHECK_EQ(objects::hash_value(Value::object({{"🚀", Value::i64(1)}, {"中", Value::i64(2)},
                                                {"\ue000", Value::i64(3)}})), "dbb01a4b");
    CHECK_EQ(objects::hash_value(Value::array({Value::f64(1e-7), Value::f64(1e-6),
        Value::f64(1e20), Value::f64(1e21), Value::f64(-0.)})), "d7dfe4f3");
    auto newer = objects::evolve_contract(c, {"3.0"});
    CHECK_EQ(objects::accept_version(newer, "1.0"), "3.0");
    CHECK_EQ(objects::accept_version(newer, "2.0"), "3.0");
    CHECK(!objects::is_contract({}));
    auto rejected = [](auto f, std::string reason) {
      try { f(); } catch (const objects::ContractError& e) { return e.reason == reason; }
      return false;
    };
    CHECK(rejected([] { objects::assert_contract({}); }, "FORGED_CONTRACT"));
    CHECK(rejected([&] { objects::accept_version(c, "3.0"); }, "VERSION_MISMATCH"));
    CHECK(rejected([&] { objects::assert_fingerprint(newer, c.fingerprint()); }, "FINGERPRINT_MISMATCH"));
  }

  {
    auto root = Value::object({{"x.y", Value::array({Value::i64(1), Value::i64(2)})}});
    auto tracker = objects::track(root);
    tracker.set({"x.y", 1}, Value::i64(7));
    tracker.erase({"x.y", 0});
    tracker.erase({"missing"});
    auto first = objects::prepare(tracker);
    auto second = objects::prepare(objects::track(root));
    tracker.replace_root(Value::null());
    auto patch = objects::adopt(first, 7);
    CHECK(second.stale() && !first.stale());
    CHECK_EQ(patch.ops().size(), 3u);
    auto initial = objects::baseline(root, {.generation = 7});
    auto updated = initial.apply(patch);
    CHECK_EQ(updated.value(), Value::object({{"x.y", Value::array({Value::i64(7)})}}));
    CHECK_EQ(updated.seq(), patch.seq());
    CHECK_EQ(initial.value(), root);
    auto fails = [](auto f, std::string reason) {
      try { f(); } catch (const std::runtime_error& e) { return e.what() == reason; }
      return false;
    };
    CHECK(fails([&] { updated.apply(patch); }, "SEQ"));
    CHECK(fails([&] { objects::baseline(Value{}).apply(patch); }, "FINGERPRINT"));
    CHECK(fails([&] { initial.apply(patch, 8); }, "GENERATION"));
    CHECK(fails([&] { initial.apply({}); }, "INVALID_DELTA"));
    for (auto key : {"__proto__", "constructor", "prototype"})
      CHECK(fails([&] { tracker.erase({"safe", key}); }, "UNSAFE_PATH"));
    CHECK(objects::apply_immutable(root, objects::adopt(objects::prepare(tracker))).is_null());
  }

  return zftest::finish();
}