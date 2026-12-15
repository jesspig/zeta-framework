#pragma once

// Document store (IF-01). Two backends behind one interface: an
// in-memory store and a SQLite-backed store. SQLite types never appear
// in this header; the adapter lives in a single translation unit.
//
// Schema handling: the store carries a schema version. Opening a file
// store migrates it stepwise up to the requested target version, each
// step in its own transaction; a failed migration rolls back and the
// previous version stays readable (E-STORE-01). Opening a store whose
// schema is newer than this build supports, or asking to downgrade,
// is rejected without touching the data.
//
// Backup/restore is the in-place user-data upgrade entry point: a
// backup is a checksummed JSON envelope of every document. Restore
// verifies version compatibility and checksum before mutating the
// target store, so a rejected backup leaves the store untouched.

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "zeta/framework/objects.hpp"

namespace zeta::framework {

inline constexpr std::int32_t kStoreSchemaCurrent = 2;

struct StoreError {
  std::string code = "E-STORE-01";
  std::string message;
};

struct StoreResult {
  std::optional<StoreError> error;
  bool ok() const { return !error.has_value(); }
};

struct GetResult {
  std::optional<Document> document;
  std::optional<StoreError> error;
  bool ok() const { return !error.has_value(); }
  bool found() const { return document.has_value(); }
};

class IStore {
 public:
  virtual ~IStore() = default;
  virtual StoreResult put(std::string id, const Document& document) = 0;
  virtual GetResult get(std::string_view id) const = 0;
  virtual StoreResult erase(std::string_view id) = 0;
  virtual std::vector<std::string> ids() const = 0;
  virtual std::size_t size() const = 0;
  virtual std::int32_t schema_version() const = 0;
  virtual StoreResult migrate_to(std::int32_t target) = 0;
};

class MemoryStore final : public IStore {
 public:
  explicit MemoryStore(std::int32_t schema_version = kStoreSchemaCurrent)
      : schema_version_(schema_version) {}
  StoreResult put(std::string id, const Document& document) override;
  GetResult get(std::string_view id) const override;
  StoreResult erase(std::string_view id) override;
  std::vector<std::string> ids() const override;
  std::size_t size() const override;
  std::int32_t schema_version() const override { return schema_version_; }
  StoreResult migrate_to(std::int32_t target) override;

 private:
  mutable std::mutex mu_;
  std::map<std::string, Document> docs_;
  std::int32_t schema_version_;
};

// SQLite-backed store. The pimpl keeps every SQLite type inside the
// adapter translation unit.
class SqliteStore final : public IStore {
 public:
  SqliteStore();
  ~SqliteStore() override;
  SqliteStore(const SqliteStore&) = delete;
  SqliteStore& operator=(const SqliteStore&) = delete;

  StoreResult put(std::string id, const Document& document) override;
  GetResult get(std::string_view id) const override;
  StoreResult erase(std::string_view id) override;
  std::vector<std::string> ids() const override;
  std::size_t size() const override;
  std::int32_t schema_version() const override;
  StoreResult migrate_to(std::int32_t target) override;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct StoreOptions {
  // Empty path selects the in-memory backend; ":memory:" selects a
  // SQLite in-memory database; any other value is a database file.
  std::string path;
  std::int32_t target_schema_version = kStoreSchemaCurrent;
};

struct OpenStoreResult {
  std::unique_ptr<IStore> store;
  std::optional<StoreError> error;
  bool ok() const { return store != nullptr && !error.has_value(); }
};

OpenStoreResult open_store(const StoreOptions& options);

struct BackupResult {
  std::optional<std::string> json;
  std::optional<StoreError> error;
  bool ok() const { return json.has_value() && !error.has_value(); }
};

BackupResult backup_store(const IStore& store);

// Restores a backup envelope. Version and checksum are verified before
// any mutation. When replace_all is true the current contents are
// cleared first; otherwise restored documents merge over existing ids.
StoreResult restore_store(IStore& store, std::string_view json, bool replace_all = true);

}  // namespace zeta::framework
