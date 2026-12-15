// SQLite adapter: the single translation unit that includes sqlite3.h.
// No SQLite type appears in any public header.

#include "store_internal.hpp"

#include <mutex>
#include <utility>

#include "sqlite3.h"
#include "zeta/runtime/json.hpp"

namespace zeta::framework {

namespace {

StoreError store_error(std::string message) {
  return StoreError{"E-STORE-01", std::move(message)};
}

bool exec_sql(sqlite3* db, const char* sql, std::string& message) {
  char* err = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
  if (err != nullptr) {
    message = err;
    sqlite3_free(err);
  }
  return rc == SQLITE_OK;
}

struct Stmt {
  sqlite3_stmt* handle = nullptr;
  ~Stmt() { if (handle != nullptr) sqlite3_finalize(handle); }
  Stmt(const Stmt&) = delete;
  Stmt& operator=(const Stmt&) = delete;
  Stmt() = default;
};

// Migration steps keyed by the version they upgrade FROM.
const char* migration_sql(std::int32_t from_version) {
  switch (from_version) {
    case 1:
      return "ALTER TABLE documents ADD COLUMN updated_seq INTEGER NOT NULL DEFAULT 0;"
             "CREATE INDEX idx_documents_contract ON documents(contract);";
    default:
      return nullptr;
  }
}

bool run_migrations(sqlite3* db, std::int32_t from, std::int32_t target,
                    std::string& message) {
  for (std::int32_t v = from; v < target; ++v) {
    const char* sql = migration_sql(v);
    if (sql == nullptr) {
      message = "no migration from schema " + std::to_string(v);
      return false;
    }
    std::string step_error;
    if (!exec_sql(db, "BEGIN IMMEDIATE;", step_error) ||
        !exec_sql(db, sql, step_error)) {
      std::string ignored;
      exec_sql(db, "ROLLBACK;", ignored);
      message = step_error;
      return false;
    }
    const std::string update =
        "UPDATE meta SET value='" + std::to_string(v + 1) +
        "' WHERE key='schema_version';";
    if (!exec_sql(db, update.c_str(), step_error)) {
      std::string ignored;
      exec_sql(db, "ROLLBACK;", ignored);
      message = step_error;
      return false;
    }
    if (!exec_sql(db, "COMMIT;", step_error)) {
      std::string ignored;
      exec_sql(db, "ROLLBACK;", ignored);
      message = step_error;
      return false;
    }
  }
  return true;
}

// Returns schema version, or -1 when no meta table exists yet.
// Sets error on a real database failure (for example a corrupt file).
std::int32_t read_existing_version(sqlite3* db, bool& exists,
                                   std::string& message) {
  exists = false;
  Stmt stmt;
  const int rc = sqlite3_prepare_v2(
      db, "SELECT value FROM meta WHERE key='schema_version';", -1,
      &stmt.handle, nullptr);
  if (rc != SQLITE_OK) {
    const std::string text = sqlite3_errmsg(db);
    if (text.find("no such table") != std::string::npos) return -1;
    message = text;
    return -2;
  }
  if (sqlite3_step(stmt.handle) == SQLITE_ROW) {
    const unsigned char* text = sqlite3_column_text(stmt.handle, 0);
    if (text == nullptr) return -1;
    exists = true;
    return std::stoi(reinterpret_cast<const char*>(text));
  }
  return -1;
}

}  // namespace

struct SqliteStore::Impl {
  sqlite3* db = nullptr;
  std::mutex mu;
  std::int32_t version = 0;
};

SqliteStore::SqliteStore() : impl_(std::make_unique<Impl>()) {}

SqliteStore::~SqliteStore() {
  if (impl_ != nullptr && impl_->db != nullptr) {
    sqlite3_close(impl_->db);
    impl_->db = nullptr;
  }
}

namespace detail {

std::unique_ptr<IStore> make_sqlite_store(const StoreOptions& options,
                                          std::optional<StoreError>* error) {
  auto fail = [&](const std::string& message) {
    *error = store_error(message);
    return std::unique_ptr<IStore>{};
  };
  if (options.target_schema_version < 1) {
    return fail("schema version must be at least 1");
  }
  if (options.target_schema_version > kStoreSchemaCurrent) {
    return fail("schema " + std::to_string(options.target_schema_version) +
                " is newer than supported " +
                std::to_string(kStoreSchemaCurrent));
  }
  auto store = std::make_unique<SqliteStore>();
  sqlite3* db = nullptr;
  const int rc = sqlite3_open_v2(
      options.path.c_str(), &db,
      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
      nullptr);
  if (rc != SQLITE_OK) {
    const std::string message =
        db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    if (db != nullptr) sqlite3_close(db);
    return fail(message);
  }
  sqlite3_busy_timeout(db, 5000);
  std::string message;
  bool exists = false;
  std::int32_t version = read_existing_version(db, exists, message);
  if (version == -2) {
    sqlite3_close(db);
    return fail(message);
  }
  if (!exists) {
    std::string create_error;
    const bool created =
        exec_sql(db, "BEGIN IMMEDIATE;", create_error) &&
        exec_sql(db,
                 "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
                 "INSERT INTO meta(key,value) VALUES('schema_version','1');"
                 "CREATE TABLE documents(id TEXT PRIMARY KEY, contract TEXT NOT NULL,"
                 " version INTEGER NOT NULL, body TEXT NOT NULL);",
                 create_error) &&
        exec_sql(db, "COMMIT;", create_error);
    if (!created) {
      std::string ignored;
      exec_sql(db, "ROLLBACK;", ignored);
      const std::string m = create_error;
      sqlite3_close(db);
      return fail(m);
    }
    version = 1;
    exists = true;
  }
  if (version > kStoreSchemaCurrent) {
    sqlite3_close(db);
    return fail("store schema " + std::to_string(version) +
                " is newer than supported " +
                std::to_string(kStoreSchemaCurrent) +
                "; data left untouched");
  }
  if (version > options.target_schema_version) {
    sqlite3_close(db);
    return fail("store schema " + std::to_string(version) +
                " is newer than requested target " +
                std::to_string(options.target_schema_version) +
                "; downgrade on open rejected");
  }
  if (version < options.target_schema_version) {
    std::string migration_error;
    if (!run_migrations(db, version, options.target_schema_version,
                        migration_error)) {
      sqlite3_close(db);
      return fail("migration to schema " +
                  std::to_string(options.target_schema_version) + " failed: " +
                  migration_error + "; previous version remains readable");
    }
    version = options.target_schema_version;
  }
  store->impl_->db = db;
  store->impl_->version = version;
  return store;
}

}  // namespace detail

namespace {

StoreResult closed_error() {
  return StoreResult{store_error("sqlite store is not open")};
}

}  // namespace

StoreResult SqliteStore::put(std::string id, const Document& document) {
  const std::lock_guard<std::mutex> lock(impl_->mu);
  if (impl_->db == nullptr) return closed_error();
  auto body_text = runtime::serialize_json(document.body);
  if (!body_text.ok()) return StoreResult{store_error("document body is not serializable")};
  Stmt stmt;
  const char* sql =
      "INSERT OR REPLACE INTO documents(id, contract, version, body)"
      " VALUES(?,?,?,?);";
  if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt.handle, nullptr) != SQLITE_OK) {
    return StoreResult{store_error(sqlite3_errmsg(impl_->db))};
  }
  sqlite3_bind_text(stmt.handle, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt.handle, 2, document.contract_name.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_int(stmt.handle, 3, document.schema_version);
  sqlite3_bind_text(stmt.handle, 4, body_text.text->c_str(), -1, SQLITE_TRANSIENT);
  if (sqlite3_step(stmt.handle) != SQLITE_DONE) {
    return StoreResult{store_error(sqlite3_errmsg(impl_->db))};
  }
  return StoreResult{std::nullopt};
}

GetResult SqliteStore::get(std::string_view id) const {
  const std::lock_guard<std::mutex> lock(impl_->mu);
  if (impl_->db == nullptr) {
    return GetResult{std::nullopt, closed_error().error};
  }
  Stmt stmt;
  const char* sql =
      "SELECT contract, version, body FROM documents WHERE id=?;";
  if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt.handle, nullptr) != SQLITE_OK) {
    return GetResult{std::nullopt, store_error(sqlite3_errmsg(impl_->db))};
  }
  const std::string key(id);
  sqlite3_bind_text(stmt.handle, 1, key.c_str(), -1, SQLITE_TRANSIENT);
  const int rc = sqlite3_step(stmt.handle);
  if (rc == SQLITE_DONE) return GetResult{std::nullopt, std::nullopt};
  if (rc != SQLITE_ROW) {
    return GetResult{std::nullopt, store_error(sqlite3_errmsg(impl_->db))};
  }
  const unsigned char* contract = sqlite3_column_text(stmt.handle, 0);
  const int version = sqlite3_column_int(stmt.handle, 1);
  const unsigned char* body = sqlite3_column_text(stmt.handle, 2);
  if (contract == nullptr || body == nullptr) {
    return GetResult{std::nullopt, store_error("corrupt document row")};
  }
  auto parsed = runtime::parse_json(
      reinterpret_cast<const char*>(body));
  if (!parsed.ok() || !parsed.value->is_object()) {
    return GetResult{std::nullopt,
                     store_error("stored document body is corrupt")};
  }
  Document doc = Document::unchecked(
      reinterpret_cast<const char*>(contract), version, *parsed.value);
  return GetResult{doc, std::nullopt};
}

StoreResult SqliteStore::erase(std::string_view id) {
  const std::lock_guard<std::mutex> lock(impl_->mu);
  if (impl_->db == nullptr) return closed_error();
  Stmt stmt;
  if (sqlite3_prepare_v2(impl_->db, "DELETE FROM documents WHERE id=?;", -1,
                         &stmt.handle, nullptr) != SQLITE_OK) {
    return StoreResult{store_error(sqlite3_errmsg(impl_->db))};
  }
  const std::string key(id);
  sqlite3_bind_text(stmt.handle, 1, key.c_str(), -1, SQLITE_TRANSIENT);
  if (sqlite3_step(stmt.handle) != SQLITE_DONE) {
    return StoreResult{store_error(sqlite3_errmsg(impl_->db))};
  }
  return StoreResult{std::nullopt};
}

std::vector<std::string> SqliteStore::ids() const {
  const std::lock_guard<std::mutex> lock(impl_->mu);
  std::vector<std::string> out;
  if (impl_->db == nullptr) return out;
  Stmt stmt;
  if (sqlite3_prepare_v2(impl_->db, "SELECT id FROM documents ORDER BY id;",
                         -1, &stmt.handle, nullptr) != SQLITE_OK) {
    return out;
  }
  while (sqlite3_step(stmt.handle) == SQLITE_ROW) {
    const unsigned char* text = sqlite3_column_text(stmt.handle, 0);
    if (text != nullptr) out.emplace_back(reinterpret_cast<const char*>(text));
  }
  return out;
}

std::size_t SqliteStore::size() const { return ids().size(); }

std::int32_t SqliteStore::schema_version() const {
  const std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->version;
}

StoreResult SqliteStore::migrate_to(std::int32_t target) {
  const std::lock_guard<std::mutex> lock(impl_->mu);
  if (impl_->db == nullptr) return closed_error();
  if (target == impl_->version) return StoreResult{std::nullopt};
  if (target < impl_->version) {
    return StoreResult{store_error("downgrade from schema " +
                                    std::to_string(impl_->version) + " to " +
                                    std::to_string(target) + " is rejected")};
  }
  if (target > kStoreSchemaCurrent) {
    return StoreResult{store_error("schema " + std::to_string(target) +
                                    " is newer than supported " +
                                    std::to_string(kStoreSchemaCurrent) +
                                    "; migration not attempted, current version remains readable")};
  }
  std::string message;
  if (!run_migrations(impl_->db, impl_->version, target, message)) {
    return StoreResult{store_error("migration failed and was rolled back: " +
                                    message)};
  }
  impl_->version = target;
  return StoreResult{std::nullopt};
}

}  // namespace zeta::framework
