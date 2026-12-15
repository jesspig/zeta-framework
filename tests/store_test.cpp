#include "test_framework.hpp"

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
  return zftest::finish();
}