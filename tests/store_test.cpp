#include "test_framework.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <thread>

#include "zeta/framework/store.hpp"
#include "zeta/runtime/json.hpp"

using namespace zeta::framework;

namespace {

Document sample_doc(const std::string& title, std::int64_t n) {
  Contract c("note", kStoreSchemaCurrent);
  c.field("title", FieldType::String, true);
  c.field("n", FieldType::I64, false);
  return Document::make(c, Value::object({
                              {"title", Value::string(title)},
                              {"n", Value::i64(n)},
                          }));
}

std::filesystem::path temp_db(const std::string& name) {
  auto path = std::filesystem::temp_directory_path() / name;
  std::error_code ec;
  std::filesystem::remove(path, ec);
  return path;
}

void exercise_store(IStore& store) {
  Document a = sample_doc("alpha", 1);
  Document b = sample_doc("beta", 2);
  CHECK(store.put("a", a).ok());
  CHECK(store.put("b", b).ok());
  CHECK_EQ(store.size(), std::size_t{2});
  auto got_a = store.get("a");
  CHECK(got_a.ok());
  CHECK(got_a.found());
  if (got_a.found()) CHECK(*got_a.document == a);
  auto missing = store.get("nope");
  CHECK(missing.ok());
  CHECK(!missing.found());
  const std::vector<std::string> expected_ids = {"a", "b"};
  CHECK(store.ids() == expected_ids);
  // Overwrite keeps one entry with the new value.
  Document a2 = sample_doc("alpha2", 3);
  CHECK(store.put("a", a2).ok());
  auto got_a2 = store.get("a");
  CHECK(got_a2.found());
  if (got_a2.found()) CHECK(*got_a2.document == a2);
  CHECK_EQ(store.size(), std::size_t{2});
  // Erase is idempotent.
  CHECK(store.erase("a").ok());
  CHECK(store.erase("a").ok());
  CHECK(!store.get("a").found());
  CHECK_EQ(store.size(), std::size_t{1});
}

}  // namespace

int main() {
  // Memory backend through the factory and directly.
  {
    auto opened = open_store(StoreOptions{"", kStoreSchemaCurrent});
    CHECK(opened.ok());
    if (opened.ok()) exercise_store(*opened.store);
  }
  {
    MemoryStore direct;
    exercise_store(direct);
  }
  // Memory migration rules.
  {
    MemoryStore mem(1);
    CHECK(mem.put("x", sample_doc("x", 1)).ok());
    CHECK(mem.migrate_to(2).ok());
    CHECK_EQ(mem.schema_version(), 2);
    CHECK(mem.get("x").found());
    auto downgrade = mem.migrate_to(1);
    CHECK(!downgrade.ok());
    CHECK(downgrade.error.has_value());
    if (downgrade.error) CHECK_EQ(downgrade.error->code, std::string("E-STORE-01"));
    CHECK_EQ(mem.schema_version(), 2);
    CHECK(mem.get("x").found());
    CHECK(!mem.migrate_to(99).ok());
    CHECK_EQ(mem.schema_version(), 2);
  }
  // Factory rejects future schema for the memory backend too.
  CHECK(!open_store(StoreOptions{"", 99}).ok());

  // SQLite in-memory backend.
  {
    auto opened = open_store(StoreOptions{":memory:", kStoreSchemaCurrent});
    CHECK(opened.ok());
    if (opened.ok()) {
      exercise_store(*opened.store);
      CHECK_EQ(opened.store->schema_version(), kStoreSchemaCurrent);
    }
  }

  // SQLite file backend: persistence across reopen.
  const auto db_path = temp_db("zeta-framework-store-test.db");
  {
    auto opened = open_store(StoreOptions{db_path.string(), 1});
    CHECK(opened.ok());
    if (opened.ok()) {
      CHECK_EQ(opened.store->schema_version(), 1);
      CHECK(opened.store->put("keep", sample_doc("persisted", 42)).ok());
    }
  }
  {
    // Reopen at current schema migrates v1 -> v2 and keeps the data.
    auto opened = open_store(StoreOptions{db_path.string(), kStoreSchemaCurrent});
    CHECK(opened.ok());
    if (opened.ok()) {
      CHECK_EQ(opened.store->schema_version(), kStoreSchemaCurrent);
      auto got = opened.store->get("keep");
      CHECK(got.found());
      if (got.found()) CHECK(*got.document == sample_doc("persisted", 42));
      // Failed migrations leave the readable version intact.
      CHECK(!opened.store->migrate_to(99).ok());
      CHECK_EQ(opened.store->schema_version(), kStoreSchemaCurrent);
      CHECK(opened.store->get("keep").found());
      CHECK(!opened.store->migrate_to(1).ok());
      CHECK(opened.store->get("keep").found());
    }
  }

  // Explicit migrate_to on an open v1 file store.
  {
    const auto path2 = temp_db("zeta-framework-store-test2.db");
    auto opened = open_store(StoreOptions{path2.string(), 1});
    CHECK(opened.ok());
    if (opened.ok()) {
      CHECK(opened.store->put("k", sample_doc("v1doc", 5)).ok());
      CHECK(opened.store->migrate_to(kStoreSchemaCurrent).ok());
      CHECK_EQ(opened.store->schema_version(), kStoreSchemaCurrent);
      auto got = opened.store->get("k");
      CHECK(got.found());
      if (got.found()) CHECK(*got.document == sample_doc("v1doc", 5));
    }
    std::error_code ec;
    std::filesystem::remove(path2, ec);
  }

  // Opening beyond-supported schema is rejected without touching data:
  // hand the v2 file back with target 99 through the factory.
  CHECK(!open_store(StoreOptions{db_path.string(), 99}).ok());
  {
    auto opened = open_store(StoreOptions{db_path.string(), kStoreSchemaCurrent});
    CHECK(opened.ok());
    if (opened.ok()) CHECK(opened.store->get("keep").found());
  }

  // Corrupt file: open fails with E-STORE-01 instead of crashing.
  {
    const auto bad_path = temp_db("zeta-framework-store-corrupt.db");
    {
      std::ofstream out(bad_path, std::ios::binary);
      out << "this is not a sqlite database file at all, just garbage bytes................";
    }
    auto opened = open_store(StoreOptions{bad_path.string(), kStoreSchemaCurrent});
    CHECK(!opened.ok());
    if (opened.error) CHECK_EQ(opened.error->code, std::string("E-STORE-01"));
    std::error_code ec;
    std::filesystem::remove(bad_path, ec);
  }

  // Backup / restore round-trip (memory -> sqlite memory).
  {
    MemoryStore source;
    CHECK(source.put("one", sample_doc("one", 1)).ok());
    CHECK(source.put("two", sample_doc("two", 2)).ok());
    auto backup = backup_store(source);
    CHECK(backup.ok());
    if (backup.ok()) {
      auto opened = open_store(StoreOptions{":memory:", kStoreSchemaCurrent});
      CHECK(opened.ok());
      if (opened.ok()) {
        CHECK(restore_store(*opened.store, *backup.json).ok());
        CHECK_EQ(opened.store->size(), std::size_t{2});
        auto got = opened.store->get("two");
        CHECK(got.found());
        if (got.found()) CHECK(*got.document == sample_doc("two", 2));

        // Tampered payload fails checksum and leaves the store untouched.
        auto tampered = *backup.json;
        const std::string needle = "\"one\"";
        const auto pos = tampered.find("alpha");
        (void)pos;
        (void)needle;
        // Corrupt one document title inside the envelope text.
        const auto tpos = tampered.find("one");
        CHECK(tpos != std::string::npos);
        if (tpos != std::string::npos) tampered[tpos] = 'X';
        auto rejected = restore_store(*opened.store, tampered);
        CHECK(!rejected.ok());
        auto still = opened.store->get("one");
        CHECK(still.found());
        if (still.found()) CHECK(*still.document == sample_doc("one", 1));

        // Future-schema backup is rejected before any mutation.
        auto parsed = zeta::runtime::parse_json(*backup.json);
        CHECK(parsed.ok());
        if (parsed.ok()) {
          parsed.value->set("schema_version", Value::i64(99));
          auto future_text = zeta::runtime::serialize_json(*parsed.value);
          CHECK(future_text.ok());
          if (future_text.ok()) {
            CHECK(!restore_store(*opened.store, *future_text.text).ok());
            CHECK(opened.store->get("one").found());
          }
        }

        // Merge restore keeps unrelated existing documents.
        MemoryStore extra;
        CHECK(extra.put("three", sample_doc("three", 3)).ok());
        auto extra_backup = backup_store(extra);
        CHECK(extra_backup.ok());
        if (extra_backup.ok()) {
          CHECK(restore_store(*opened.store, *extra_backup.json, false).ok());
          CHECK_EQ(opened.store->size(), std::size_t{3});
          CHECK(opened.store->get("one").found());
        }
      }
    }
    // Non-backup JSON is rejected.
    CHECK(!restore_store(source, "{\"hello\":1}").ok());
    CHECK(!restore_store(source, "not json").ok());
  }

  // Concurrent puts from several threads land exactly once per id.
  {
    auto opened = open_store(StoreOptions{":memory:", kStoreSchemaCurrent});
    CHECK(opened.ok());
    if (opened.ok()) {
      IStore& store = *opened.store;
      std::vector<std::thread> threads;
      for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&store, t] {
          for (int i = 0; i < 50; ++i) {
            store.put("t" + std::to_string(t) + "-" + std::to_string(i),
                      sample_doc("concurrent", i));
          }
        });
      }
      for (auto& th : threads) th.join();
      CHECK_EQ(store.size(), std::size_t{200});
    }
  }

  std::error_code ec;
  std::filesystem::remove(db_path, ec);
  {
    auto store = objects::open_store();
    auto table = store->define_table("counter", Value::i64(0));
    std::promise<void> release;
    auto gate = release.get_future();
    auto first = store->transact_async([&](objects::CommitContext& tx) {
      tx.write(table, Value::i64(1));
      gate.wait();
      return tx.write(table, Value::i64(2));
    });
    auto second = store->commit_async(table, Value::i64(3));
    CHECK_EQ(store->version(table), 0u);
    release.set_value();
    CHECK_EQ(first.get(), 2u);
    CHECK_EQ(second.get(), 3u);
    CHECK_EQ(store->read(table), Value::i64(3));
    std::future<std::uint64_t> nested;
    store->transact([&](objects::CommitContext& tx) {
      nested = store->commit_async(table, Value::i64(5));
      tx.write(table, Value::i64(4));
    });
    CHECK_EQ(nested.get(), 5u);
    store->close();
    store->close();
    CHECK(store->closed());
    try { store->commit(table, {}); CHECK(false); }
    catch (const std::runtime_error& e) { CHECK_EQ(std::string(e.what()), "STORE_CLOSED"); }
  }

  {
    auto s = objects::open_store();
    auto a = objects::open_document(*s, objects::define_document({"a", sample_doc("one", 1).body}));
    auto b = objects::open_document(*s, objects::define_document({"b", Value::i64(0)}));
    objects::transact_documents(*s, [&](auto& tx) {
      auto& draft = tx.draft(a);
      CHECK(&draft == &tx.draft(a));
      std::reverse(draft.as_object_mut()->begin(), draft.as_object_mut()->end());
    });
    CHECK_EQ(s->version(a.table()), 0u);
    objects::transact_documents(*s, [&](auto& tx) {
      tx.draft(a).set("n", Value::i64(2));
      tx.put(b, Value::i64(9));
      CHECK_EQ(tx.get(b), Value::i64(9));
    });
    CHECK_EQ(s->version(a.table()), 1u);
    CHECK_EQ(s->version(b.table()), 1u);
    objects::transact_documents(*s, [&](auto& tx) { tx.retire(b); tx.abort(); });
    CHECK_EQ(s->read(b.table()), Value::i64(9));
    try {
      objects::transact_documents(*s, [&](auto& tx) { tx.retire(b); throw std::runtime_error("boom"); });
      CHECK(false);
    } catch (const std::runtime_error& e) { CHECK_EQ(std::string(e.what()), "boom"); }
    CHECK_EQ(s->version(b.table()), 1u);
    objects::transact_documents_async(*s, [&](auto& tx) {
      return std::async(std::launch::async, [&] { tx.retire(b); });
    }).get();
    CHECK(s->read(b.table()).is_null());
    CHECK_EQ(s->version(b.table()), 2u);
  }

  for (int phase = 0; phase < 3; ++phase) {
    auto path = temp_db("zf-recovery-" + std::to_string(phase) + ".sqlite");
    objects::StoreFaults faults;
    auto fail = [](const objects::Writes& writes) {
      if (writes.size() != 2) throw std::runtime_error("partial");
      throw std::runtime_error("injected");
    };
    if (phase == 0) faults.before_commit = fail;
    if (phase == 1) faults.during_commit = fail;
    if (phase == 2) faults.after_commit = fail;
    auto s = objects::open_sqlite_store({path.string(), "writer", [] { return 0; }, faults});
    CHECK_EQ(s->pragma("journal_mode"), Value::string("wal"));
    CHECK_EQ(s->pragma("synchronous"), Value::i64(2));
    CHECK_EQ(s->pragma("busy_timeout"), Value::i64(2000));
    try { s->pragma("user_version; DELETE FROM tables"); CHECK(false); }
    catch (const std::runtime_error& e) { CHECK(std::string(e.what()).starts_with("PRAGMA_NOT_ALLOWED")); }
    auto a = s->define_table("a", Value::i64(0));
    auto b = s->define_table("b", Value::i64(0));
    try {
      s->transact([&](auto& tx) { tx.write(a, Value::i64(100)); tx.write(b, Value::i64(200)); });
      CHECK(false);
    } catch (const std::runtime_error& e) { CHECK_EQ(std::string(e.what()), "injected"); }
    CHECK_EQ(s->state(), "unknown-outcome");
    s->close();
    auto reopened = objects::open_sqlite_store({path.string()});
    auto pending = reopened->pending();
    CHECK_EQ(pending.size(), 1u);
    CHECK_EQ(pending.at(0).id, "1:writer:1");
    CHECK_EQ(pending.at(0).created_at, "1970-01-01T00:00:00.000Z");
    auto report = reopened->recover();
    CHECK_EQ(report.committed.size(), phase == 2 ? 1u : 0u);
    CHECK_EQ(report.retryable.size(), phase == 2 ? 0u : 1u);
    CHECK_EQ(report.state, "ready");
    CHECK(reopened->pending().empty());
    a = reopened->define_table("a", {});
    b = reopened->define_table("b", {});
    CHECK_EQ(reopened->read(a), Value::i64(phase == 2 ? 100 : 0));
    CHECK_EQ(reopened->read(b), Value::i64(phase == 2 ? 200 : 0));
    CHECK_EQ(reopened->version(b), phase == 2 ? 1u : 0u);
    reopened->commit(b, Value::i64(4));
    reopened->checkpoint();
    CHECK_EQ(reopened->commits().back().seq, phase == 2 ? 2u : 1u);
    reopened->close();
    std::filesystem::remove(path);
  }

  {
    objects::StoreFaults faults;
    faults.during_commit = [](const objects::Writes&) {
      return std::async(std::launch::deferred, [] { throw std::runtime_error("async-fault"); });
    };
    auto store = objects::open_store(faults);
    auto table = store->define_table("async", Value{});
    try { store->commit(table, Value::i64(1)); CHECK(false); }
    catch (const std::runtime_error& e) { CHECK_EQ(std::string(e.what()), "async-fault"); }
    CHECK_EQ(store->version(table), 0u);
  }

  return zftest::finish();
}