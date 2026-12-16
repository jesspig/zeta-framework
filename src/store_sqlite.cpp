// SQLite adapter: the single translation unit that includes sqlite3.h.
// No SQLite type appears in any public header.

#include "store_internal.hpp"

#include <atomic>
#include <chrono>
#include <ctime>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <random>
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

namespace zeta::framework::objects {

namespace {
void execute(sqlite3* db, const char* sql) {
  std::string message;
  if (!exec_sql(db, sql, message)) throw std::runtime_error(message);
}

struct Transaction {
  sqlite3* db;
  explicit Transaction(sqlite3* conn) : db(conn) { execute(db, "BEGIN IMMEDIATE"); }
  void commit() { execute(db, "COMMIT"); db = nullptr; }
  ~Transaction() { if (db) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); }
};

class Query {
 public:
  Query(sqlite3* db, const char* sql) : db_(db) {
    check(sqlite3_prepare_v2(db, sql, -1, &stmt_.handle, nullptr));
  }
  Query& bind(int pos, const std::string& s) {
    check(sqlite3_bind_text64(stmt_.handle, pos, s.data(), s.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
    return *this;
  }
  Query& bind(int pos, std::uint64_t n) {
    check(sqlite3_bind_int64(stmt_.handle, pos, n));
    return *this;
  }
  bool step() {
    auto code = sqlite3_step(stmt_.handle);
    if (code == SQLITE_ROW) return true;
    if (code != SQLITE_DONE) check(code);
    return false;
  }
  std::string text(int index = 0) const {
    auto p = sqlite3_column_text(stmt_.handle, index);
    if (!p) throw std::runtime_error("INVALID_ROW");
    return {reinterpret_cast<const char*>(p), static_cast<std::size_t>(sqlite3_column_bytes(stmt_.handle, index))};
  }
  std::int64_t number() const { return sqlite3_column_int64(stmt_.handle, 0); }
 private:
  void check(int rc) const {
    if (rc != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db_));
  }
  sqlite3* db_;
  Stmt stmt_;
};

std::string iso_date(std::int64_t millis) {
  using namespace std::chrono;
  auto instant = sys_time<milliseconds>(milliseconds(millis));
  auto day = floor<days>(instant);
  year_month_day date(day);
  hh_mm_ss time(instant - day);
  std::ostringstream out;
  out << std::setfill('0') << std::setw(4) << int(date.year()) << '-'
      << std::setw(2) << unsigned(date.month()) << '-' << std::setw(2) << unsigned(date.day())
      << 'T' << std::setw(2) << time.hours().count() << ':' << std::setw(2) << time.minutes().count()
      << ':' << std::setw(2) << time.seconds().count() << '.' << std::setw(3) << time.subseconds().count() << 'Z';
  return out.str();
}

std::string encode(const Value& value) {
  auto json = runtime::serialize_json(value);
  if (!json.ok()) throw std::runtime_error("INVALID_JSON");
  return *json.text;
}

Value decode(const std::string& text) {
  auto parsed = runtime::parse_json(text);
  if (!parsed.ok()) throw std::runtime_error("INVALID_JSON");
  return std::move(*parsed.value);
}

std::string payload(const CommitRecord& r) {
  Value::Array writes;
  for (auto& w : r.writes) {
    writes.push_back(Value::object({{"table", Value::string(w.table)},
        {"version", Value::i64(w.version)}, {"value", w.value}}));
  }
  return encode(Value::object({{"id", Value::string(r.id)}, {"seq", Value::i64(r.seq)},
      {"writes", Value::array(std::move(writes))}, {"createdAt", Value::string(r.created_at)}}));
}

CommitRecord parse_record(const Value& v) {
  auto field = [](const Value& obj, const char* key, ValueType type) -> const Value& {
    auto value = obj.find(key);
    if (!value || value->type() != type) throw std::runtime_error("INVALID_COMMIT");
    return *value;
  };
  auto number = [&](const Value& obj, const char* key) {
    auto n = *field(obj, key, ValueType::I64).as_i64();
    if (n < 0) throw std::runtime_error("INVALID_COMMIT");
    return static_cast<std::uint64_t>(n);
  };
  CommitRecord r{*field(v, "id", ValueType::String).as_string(), number(v, "seq"), {},
                 *field(v, "createdAt", ValueType::String).as_string()};
  for (auto& w : *field(v, "writes", ValueType::Array).as_array()) {
    if (!w.find("value")) throw std::runtime_error("INVALID_COMMIT");
    r.writes.push_back({*field(w, "table", ValueType::String).as_string(),
                        number(w, "version"), *w.find("value")});
  }
  return r;
}
}  // namespace

class SqliteStore::Database final : public detail::Backend {
 public:
  explicit Database(const SqliteStoreOptions& options) : owner_(options.owner), now_(options.now) {
    static std::atomic_uint64_t seed{0};
    if (owner_.empty()) owner_ = std::to_string(std::random_device{}()) + ":" + std::to_string(++seed);
    auto parent = std::filesystem::path(options.path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent);
    sqlite3* raw = nullptr;
    int rc = sqlite3_open_v2(options.path.c_str(), &raw,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    db_.reset(raw);
    if (rc != SQLITE_OK) throw std::runtime_error(raw ? sqlite3_errmsg(raw) : "OPEN_FAILED");
    execute(raw,
        "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA busy_timeout=2000;"
        "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY,value TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS tables(name TEXT PRIMARY KEY,version INTEGER NOT NULL,value TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS commits(id TEXT PRIMARY KEY,seq INTEGER NOT NULL UNIQUE,"
        "payload TEXT NOT NULL,created_at TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS outbox(id TEXT PRIMARY KEY,seq INTEGER NOT NULL,payload TEXT NOT NULL,"
        "status TEXT NOT NULL DEFAULT 'inflight');"
        "INSERT INTO meta(key,value) VALUES('version','1') ON CONFLICT(key) DO UPDATE SET value=excluded.value;");
  }

  void install(const std::string& name, Value initial) override {
    std::lock_guard lock(mu_);
    Query q(conn(), "INSERT INTO tables(name,version,value) VALUES(?,0,?) ON CONFLICT(name) DO NOTHING");
    q.bind(1, name).bind(2, encode(initial)).step();
  }

  CommitWriteView row(const std::string& name) const override {
    std::lock_guard lock(mu_);
    Query q(conn(), "SELECT version,value FROM tables WHERE name=?");
    if (!q.bind(1, name).step()) throw std::runtime_error("UNKNOWN_TABLE");
    if (q.number() < 0) throw std::runtime_error("INVALID_VERSION");
    return {name, static_cast<std::uint64_t>(q.number()), decode(q.text(1))};
  }

  void publish(const Writes& writes, const StoreFaults& hooks) override {
    using namespace std::chrono;
    auto now = now_ ? now_() : duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    std::unique_lock lock(mu_);
    auto db = conn();
    std::uint64_t seq;
    {
      Query q(db, "SELECT COALESCE(MAX(seq),0) FROM commits");
      q.step();
      seq = static_cast<std::uint64_t>(q.number()) + 1;
    }
    auto id = std::to_string(seq) + ":" + owner_ + ":" + std::to_string(++id_seed_);
    auto timestamp = iso_date(now);
    auto json = payload({id, seq, writes, timestamp});
    {
      Transaction intent(db);
      Query(db, "INSERT INTO outbox(id,seq,payload) VALUES(?,?,?)")
          .bind(1, id).bind(2, seq).bind(3, json).step();
      intent.commit();
    }
    lock.unlock();
    if (hooks.before_commit) hooks.before_commit(writes);
    lock.lock();
    {
      Transaction group(db);
      if (hooks.during_commit) {
        std::exception_ptr failure;
        lock.unlock();
        try { hooks.during_commit(writes); }
        catch (...) { failure = std::current_exception(); }
        lock.lock();
        if (failure) std::rethrow_exception(failure);
      }
      for (auto& w : writes) {
        Query(db, "INSERT INTO tables(name,version,value) VALUES(?,?,?) ON CONFLICT(name) DO UPDATE "
                  "SET version=excluded.version,value=excluded.value")
            .bind(1, w.table).bind(2, w.version).bind(3, encode(w.value)).step();
      }
      Query(db, "INSERT INTO commits(id,seq,payload,created_at) VALUES(?,?,?,?)")
          .bind(1, id).bind(2, seq).bind(3, json).bind(4, timestamp).step();
      group.commit();
    }
    lock.unlock();
    if (hooks.after_commit) hooks.after_commit(writes);
    lock.lock();
    Query(db, "DELETE FROM outbox WHERE id=?").bind(1, id).step();
  }

  void close() override {
    std::lock_guard lock(mu_);
    db_.reset();
  }

  Value pragma(std::string_view name) const {
    std::lock_guard lock(mu_);
    const char* sql;
    if (name == "journal_mode") sql = "PRAGMA journal_mode";
    else if (name == "synchronous") sql = "PRAGMA synchronous";
    else if (name == "busy_timeout") sql = "PRAGMA busy_timeout";
    else if (name == "user_version") sql = "PRAGMA user_version";
    else throw std::runtime_error("PRAGMA_NOT_ALLOWED: " + std::string(name));
    Query q(conn(), sql);
    q.step();
    return name == "journal_mode" ? Value::string(q.text()) : Value::i64(q.number());
  }

  std::string state() const {
    std::lock_guard lock(mu_);
    return Query(conn(), "SELECT 1 FROM outbox WHERE status='inflight' LIMIT 1").step()
        ? "unknown-outcome" : "ready";
  }

  std::vector<CommitRecord> records(bool pending) const {
    std::lock_guard lock(mu_);
    Query q(conn(), pending ? "SELECT payload FROM outbox WHERE status='inflight' ORDER BY seq"
                            : "SELECT payload FROM commits ORDER BY seq");
    std::vector<CommitRecord> out;
    while (q.step()) out.push_back(parse_record(decode(q.text())));
    return out;
  }

  RecoveryReport recover() {
    std::lock_guard lock(mu_);
    Transaction tx(conn());
    RecoveryReport report;
    Query q(conn(), "SELECT id,EXISTS(SELECT 1 FROM commits WHERE commits.id=outbox.id) "
                    "FROM outbox WHERE status='inflight'");
    while (q.step()) {
      auto& ids = q.text(1) == "1" ? report.committed : report.retryable;
      ids.push_back(q.text());
    }
    execute(conn(), "DELETE FROM outbox WHERE status='inflight'");
    tx.commit();
    report.state = state();
    return report;
  }

  void checkpoint() {
    std::lock_guard lock(mu_);
    execute(conn(), "PRAGMA wal_checkpoint(TRUNCATE)");
  }

 private:
  sqlite3* conn() const {
    if (!db_) throw std::runtime_error("STORE_CLOSED");
    return db_.get();
  }
  std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> db_{nullptr, sqlite3_close_v2};
  mutable std::recursive_mutex mu_;
  std::string owner_;
  std::function<std::int64_t()> now_;
  std::uint64_t id_seed_ = 0;
};

SqliteStore::SqliteStore(SqliteStoreOptions options)
    : Store(std::make_unique<Database>(options), std::move(options.faults)) {}

SqliteStore::Database& SqliteStore::db() const { return static_cast<Database&>(backend()); }
Value SqliteStore::pragma(std::string_view name) const { return db().pragma(name); }
std::string SqliteStore::state() const { return db().state(); }
std::vector<CommitRecord> SqliteStore::commits() const { return db().records(false); }
std::vector<CommitRecord> SqliteStore::pending() const { return db().records(true); }
RecoveryReport SqliteStore::recover() { return db().recover(); }
void SqliteStore::checkpoint() { db().checkpoint(); }

std::unique_ptr<SqliteStore> open_sqlite_store(SqliteStoreOptions options) {
  return std::make_unique<SqliteStore>(std::move(options));
}

}  // namespace zeta::framework::objects
