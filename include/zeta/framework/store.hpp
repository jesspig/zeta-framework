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
#include <deque>
#include <functional>
#include <future>
#include <type_traits>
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

namespace zeta::framework::objects {

class Store;
class Table {
 public:
  Table() = default;
  const std::string& name() const { return name_; }
 private:
  std::string name_;
  std::shared_ptr<const int> owner_;
  friend class Store;
  friend class Tx;
};

struct CommitWriteView {
  std::string table;
  std::uint64_t version;
  Value value;
};
using Writes = std::vector<CommitWriteView>;
namespace detail {
class Backend;
template <class Work, class Context>
auto invoke_work(Work& work, Context& ctx) {
  if constexpr (requires { std::invoke(work, ctx).get(); } &&
                requires { std::invoke(work, ctx).wait(); }) {
    return std::invoke(work, ctx).get();
  } else {
    return std::invoke(work, ctx);
  }
}
}  // namespace detail

class CommitHook {
 public:
  CommitHook() = default;
  template <class F>
  CommitHook(F fn) : call_([fn = std::move(fn)](const Writes& writes) mutable {
    detail::invoke_work(fn, writes);
  }) {}
  explicit operator bool() const { return static_cast<bool>(call_); }
  void operator()(const Writes& writes) const { call_(writes); }
 private:
  std::function<void(const Writes&)> call_;
};
struct StoreFaults {
  CommitHook before_commit{}, during_commit{}, after_commit{};
};

class CommitContext {
 public:
  CommitContext(const CommitContext&) = delete;
  Value read(const Table&) const;
  std::uint64_t write(const Table&, Value);
  std::uint64_t version(const Table&) const;
 private:
  explicit CommitContext(Store& store) : store_(store) {}
  Store& store_;
  Writes staged_;
  friend class Store;
};

class Store {
 public:
  explicit Store(std::unique_ptr<detail::Backend>, StoreFaults);

  virtual ~Store();
  Store(const Store&) = delete;
  Table define_table(std::string name, Value initial);
  Value read(const Table&) const;
  std::uint64_t version(const Table&) const;
  std::future<std::uint64_t> commit_async(Table, Value);
  std::uint64_t commit(Table, Value);
  bool closed() const;
  std::shared_future<void> close_async();
  void close();

  template <class Work>
  auto transact_async(Work work) {
    auto run = [this, work = std::move(work)]() mutable {
      CommitContext tx(*this);
      if constexpr (std::is_void_v<decltype(detail::invoke_work(work, tx))>) {
        detail::invoke_work(work, tx);
        flush(tx);
      } else {
        auto result = detail::invoke_work(work, tx);
        flush(tx);
        return result;
      }
    };
    auto task = std::make_shared<std::packaged_task<decltype(run())()>>(std::move(run));
    auto result = task->get_future();
    enqueue([task] { (*task)(); });
    return result;
  }

  template <class Work>
  auto transact(Work work) {
    check_sync();
    return transact_async(std::move(work)).get();
  }

 protected:
  detail::Backend& backend() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  void check_sync() const;
  void check_table(const Table&) const;
  void enqueue(std::function<void()>);
  void flush(CommitContext&);
  friend class CommitContext;
};

std::unique_ptr<Store> open_store(StoreFaults faults = {});

struct DocumentSpec {
  std::string name;
  Value initial;
  std::string version = "1.0";
};

class DocumentDef {
 public:
  DocumentDef() = default;
  const DocumentSpec& spec() const;
 private:
  std::shared_ptr<const DocumentSpec> spec_;
  friend DocumentDef define_document(DocumentSpec);
};

class DocumentHandle {
 public:
  DocumentHandle() = default;
  const DocumentDef& definition() const { return definition_; }
  const std::string& name() const { return definition_.spec().name; }
  const Table& table() const;
 private:
  DocumentDef definition_;
  Table table_;
  friend DocumentHandle open_document(Store&, DocumentDef);
};

DocumentDef define_document(DocumentSpec);
DocumentHandle open_document(Store&, DocumentDef);

class Tx {
 public:
  Tx(const Tx&) = delete;
  Value& draft(const DocumentHandle&);
  void put(const DocumentHandle&, Value);
  void retire(const DocumentHandle&);
  Value get(const DocumentHandle&) const;
  void abort(std::string_view = {}) { aborted_ = true; }
  bool aborted() const { return aborted_; }

  template <class Work>
  static auto transaction(Work work) {
    return [work = std::move(work)](CommitContext& ctx) mutable {
      Tx tx(ctx);
      if constexpr (std::is_void_v<decltype(detail::invoke_work(work, tx))>) {
        detail::invoke_work(work, tx);
        tx.stage();
      } else {
        auto result = detail::invoke_work(work, tx);
        tx.stage();
        return result;
      }
    };
  }
 private:
  struct Entry { Table table; Value base, current; bool retired = false; };
  explicit Tx(CommitContext& ctx) : ctx_(ctx) {}
  Entry& entry(const DocumentHandle&);
  void stage();
  CommitContext& ctx_;
  std::deque<Entry> drafts_;
  bool aborted_ = false;
};

template <class Work>
auto transact_documents(Store& store, Work work) {
  return store.transact(Tx::transaction(std::move(work)));
}

template <class Work>
auto transact_documents_async(Store& store, Work work) {
  return store.transact_async(Tx::transaction(std::move(work)));
}

struct SqliteStoreOptions {
  std::string path;
  std::string owner{};
  std::function<std::int64_t()> now{};
  StoreFaults faults{};
};

struct CommitRecord {
  std::string id;
  std::uint64_t seq;
  Writes writes;
  std::string created_at;
};

struct RecoveryReport {
  std::string state;
  std::vector<std::string> committed, retryable;
};

class SqliteStore final : public Store {
 public:
  explicit SqliteStore(SqliteStoreOptions options);
  Value pragma(std::string_view name) const;
  std::string state() const;
  std::vector<CommitRecord> commits() const;
  std::vector<CommitRecord> pending() const;
  RecoveryReport recover();
  void checkpoint();
 private:
  class Database;
  Database& db() const;
};

std::unique_ptr<SqliteStore> open_sqlite_store(SqliteStoreOptions options);

}  // namespace zeta::framework::objects
