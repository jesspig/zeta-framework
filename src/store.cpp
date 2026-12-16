#include "zeta/framework/store.hpp"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <set>
#include <thread>
#include <utility>

#include "sha256.hpp"
#include "store_internal.hpp"
#include "zeta/runtime/json.hpp"

namespace zeta::framework {
namespace {

StoreError store_error(std::string message) {
  return StoreError{"E-STORE-01", std::move(message)};
}

std::string docs_checksum(const std::map<std::string, Document>& docs) {
  std::string payload;
  for (const auto& kv : docs) {
    auto text = kv.second.to_json();
    payload += kv.first;
    payload.push_back('\t');
    if (text.ok()) payload += *text.text;
    payload.push_back('\n');
  }
  return detail::sha256_hex(payload);
}

}  // namespace

// --- MemoryStore -------------------------------------------------------

StoreResult MemoryStore::put(std::string id, const Document& document) {
  const std::lock_guard<std::mutex> lock(mu_);
  docs_[std::move(id)] = document;
  return StoreResult{std::nullopt};
}

GetResult MemoryStore::get(std::string_view id) const {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = docs_.find(std::string(id));
  if (it == docs_.end()) return GetResult{std::nullopt, std::nullopt};
  return GetResult{it->second, std::nullopt};
}

StoreResult MemoryStore::erase(std::string_view id) {
  const std::lock_guard<std::mutex> lock(mu_);
  docs_.erase(std::string(id));
  return StoreResult{std::nullopt};
}

std::vector<std::string> MemoryStore::ids() const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::string> out;
  out.reserve(docs_.size());
  for (const auto& kv : docs_) out.push_back(kv.first);
  return out;
}

std::size_t MemoryStore::size() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return docs_.size();
}

StoreResult MemoryStore::migrate_to(std::int32_t target) {
  const std::lock_guard<std::mutex> lock(mu_);
  if (target == schema_version_) return StoreResult{std::nullopt};
  if (target < schema_version_) {
    return StoreResult{store_error("downgrade from schema " +
                                    std::to_string(schema_version_) + " to " +
                                    std::to_string(target) + " is rejected")};
  }
  if (target > kStoreSchemaCurrent) {
    return StoreResult{store_error("schema " + std::to_string(target) +
                                    " is newer than supported " +
                                    std::to_string(kStoreSchemaCurrent))};
  }
  schema_version_ = target;
  return StoreResult{std::nullopt};
}

// --- Factory -----------------------------------------------------------

OpenStoreResult open_store(const StoreOptions& options) {
  if (options.path.empty()) {
    if (options.target_schema_version > kStoreSchemaCurrent) {
      return OpenStoreResult{
          nullptr, store_error("schema " +
                               std::to_string(options.target_schema_version) +
                               " is newer than supported " +
                               std::to_string(kStoreSchemaCurrent))};
    }
    if (options.target_schema_version < 1) {
      return OpenStoreResult{nullptr,
                             store_error("schema version must be at least 1")};
    }
    return OpenStoreResult{
        std::make_unique<MemoryStore>(options.target_schema_version),
        std::nullopt};
  }
  std::optional<StoreError> error;
  auto store = detail::make_sqlite_store(options, &error);
  if (error.has_value()) return OpenStoreResult{nullptr, *error};
  return OpenStoreResult{std::move(store), std::nullopt};
}

// --- Backup / restore --------------------------------------------------

BackupResult backup_store(const IStore& store) {
  std::map<std::string, Document> docs;
  for (const auto& id : store.ids()) {
    auto got = store.get(id);
    if (got.error.has_value()) {
      return BackupResult{std::nullopt, got.error};
    }
    if (got.document.has_value()) docs.emplace(id, *got.document);
  }
  Value::Object members;
  Value::Object doc_members;
  for (const auto& kv : docs) {
    doc_members.emplace_back(kv.first, kv.second.to_value());
  }
  members.emplace_back("kind", Value::string("zeta-framework-backup"));
  members.emplace_back("version", Value::i64(1));
  members.emplace_back("schema_version", Value::i64(store.schema_version()));
  members.emplace_back("checksum", Value::string(docs_checksum(docs)));
  members.emplace_back("documents", Value::object(std::move(doc_members)));
  auto text = runtime::serialize_json(Value::object(std::move(members)));
  if (!text.ok()) {
    return BackupResult{
        std::nullopt,
        store_error(text.error ? text.error->message : "backup serialize failed")};
  }
  return BackupResult{*text.text, std::nullopt};
}

StoreResult restore_store(IStore& store, std::string_view json, bool replace_all) {
  auto parsed = runtime::parse_json(json);
  if (!parsed.ok()) {
    return StoreResult{store_error(parsed.error ? parsed.error->message
                                                 : "backup parse failed")};
  }
  const Value& envelope = *parsed.value;
  if (!envelope.is_object()) {
    return StoreResult{store_error("backup envelope must be an object")};
  }
  const Value* kind = envelope.find("kind");
  if (kind == nullptr || !kind->is_string() ||
      *kind->as_string() != "zeta-framework-backup") {
    return StoreResult{store_error("not a zeta-framework backup envelope")};
  }
  const Value* schema = envelope.find("schema_version");
  if (schema == nullptr || !schema->as_i64().has_value()) {
    return StoreResult{store_error("backup schema_version must be an integer")};
  }
  const auto backup_schema = static_cast<std::int32_t>(*schema->as_i64());
  if (backup_schema > kStoreSchemaCurrent) {
    return StoreResult{store_error(
        "backup schema " + std::to_string(backup_schema) +
        " is newer than supported " + std::to_string(kStoreSchemaCurrent) +
        "; backup rejected, store untouched")};
  }
  const Value* checksum = envelope.find("checksum");
  const Value* documents = envelope.find("documents");
  if (checksum == nullptr || !checksum->is_string() ||
      documents == nullptr || !documents->is_object()) {
    return StoreResult{store_error("backup needs string checksum and documents object")};
  }
  std::map<std::string, Document> docs;
  for (const auto& kv : *documents->as_object()) {
    auto doc = document_from_value(kv.second);
    if (!doc.ok()) {
      return StoreResult{store_error("backup document " + kv.first +
                                     " is malformed: " +
                                     (doc.error ? *doc.error : std::string("unknown")))};
    }
    docs.emplace(kv.first, *doc.document);
  }
  if (docs_checksum(docs) != *checksum->as_string()) {
    return StoreResult{store_error("backup checksum mismatch; store untouched")};
  }
  if (replace_all) {
    for (const auto& id : store.ids()) {
      auto erased = store.erase(id);
      if (!erased.ok()) return erased;
    }
  }
  for (const auto& kv : docs) {
    auto put = store.put(kv.first, kv.second);
    if (!put.ok()) return put;
  }
  return StoreResult{std::nullopt};
}

}  // namespace zeta::framework

namespace zeta::framework::objects {

namespace {
class MemoryBackend final : public detail::Backend {
 public:
  void install(const std::string& key, Value initial) override {
    std::lock_guard lock(mu_);
    rows_.emplace(key, CommitWriteView{key, 0, std::move(initial)});
  }
  CommitWriteView row(const std::string& key) const override {
    std::lock_guard lock(mu_);
    return rows_.at(key);
  }
  void publish(const Writes& writes, const StoreFaults& hooks) override {
    if (hooks.before_commit) hooks.before_commit(writes);
    if (hooks.during_commit) hooks.during_commit(writes);
    auto copy = writes;
    {
      std::lock_guard lock(mu_);
      for (auto& w : copy) rows_.at(w.table) = std::move(w);
    }
    if (hooks.after_commit) hooks.after_commit(writes);
  }
 private:
  mutable std::mutex mu_;
  std::map<std::string, CommitWriteView> rows_;
};
}  // namespace

struct Store::Impl {
  std::unique_ptr<detail::Backend> backend;
  StoreFaults hooks;
  std::shared_ptr<const int> identity = std::make_shared<const int>(0);
  std::set<std::string> names;
  std::mutex mu;
  std::condition_variable ready;
  std::deque<std::function<void()>> queue;
  bool closed = false;
  std::shared_future<void> closing;
  std::thread worker;

  void drain() {
    std::unique_lock lock(mu);
    while (!closed) {
      ready.wait(lock, [&] { return !queue.empty(); });
      auto task = std::move(queue.front());
      queue.pop_front();
      lock.unlock();
      task();
      task = {};
      lock.lock();
    }
  }
};

Store::Store(std::unique_ptr<detail::Backend> backend, StoreFaults faults)
    : impl_(std::make_unique<Impl>()) {
  impl_->backend = std::move(backend);
  impl_->hooks = std::move(faults);
  impl_->worker = std::thread([this] { impl_->drain(); });
}

Store::~Store() {
  close_async().wait();
  impl_->worker.join();
}

std::unique_ptr<Store> open_store(StoreFaults faults) {
  return std::make_unique<Store>(std::make_unique<MemoryBackend>(), std::move(faults));
}

void Store::check_sync() const {
  if (std::this_thread::get_id() == impl_->worker.get_id())
    throw std::runtime_error("SINGLE_WRITER_VIOLATION");
}

void Store::enqueue(std::function<void()> work) {
  std::lock_guard lock(impl_->mu);
  if (impl_->closing.valid()) throw std::runtime_error("STORE_CLOSED");
  impl_->queue.push_back(std::move(work));
  impl_->ready.notify_one();
}

bool Store::closed() const {
  std::lock_guard lock(impl_->mu);
  return impl_->closed;
}

std::shared_future<void> Store::close_async() {
  std::lock_guard lock(impl_->mu);
  if (!impl_->closing.valid()) {
    auto task = std::make_shared<std::packaged_task<void()>>([this] {
      {
        std::lock_guard guard(impl_->mu);
        impl_->closed = true;
      }
      impl_->backend->close();
    });
    impl_->closing = task->get_future().share();
    impl_->queue.push_back([task] { (*task)(); });
    impl_->ready.notify_one();
  }
  return impl_->closing;
}

void Store::close() { check_sync(); close_async().get(); }

Table Store::define_table(std::string name, Value initial) {
  Table table;
  {
    std::lock_guard lock(impl_->mu);
    if (impl_->closing.valid()) throw std::runtime_error("STORE_CLOSED");
    if (!impl_->names.insert(name).second) throw std::runtime_error("TABLE_EXISTS: " + name);
  }
  impl_->backend->install(name, std::move(initial));
  table.name_ = std::move(name);
  table.owner_ = impl_->identity;
  return table;
}

void Store::check_table(const Table& table) const {
  if (!table.owner_) throw std::runtime_error("INVALID_TABLE");
  if (table.owner_ != impl_->identity) throw std::runtime_error("UNKNOWN_TABLE");
}

Value Store::read(const Table& table) const {
  check_table(table);
  return impl_->backend->row(table.name()).value;
}

std::uint64_t Store::version(const Table& table) const {
  check_table(table);
  return impl_->backend->row(table.name()).version;
}

void Store::flush(CommitContext& tx) {
  if (!tx.staged_.empty()) impl_->backend->publish(tx.staged_, impl_->hooks);
}

std::future<std::uint64_t> Store::commit_async(Table table, Value value) {
  check_table(table);
  return transact_async([table = std::move(table), value = std::move(value)](CommitContext& tx) mutable {
    return tx.write(table, std::move(value));
  });
}

std::uint64_t Store::commit(Table table, Value value) {
  check_sync();
  return commit_async(std::move(table), std::move(value)).get();
}

Value CommitContext::read(const Table& table) const {
  store_.check_table(table);
  for (auto& w : staged_) if (w.table == table.name()) return w.value;
  return store_.read(table);
}

std::uint64_t CommitContext::version(const Table& table) const {
  store_.check_table(table);
  for (auto& w : staged_) if (w.table == table.name()) return w.version;
  return store_.version(table);
}

std::uint64_t CommitContext::write(const Table& table, Value value) {
  store_.check_table(table);
  for (auto& w : staged_) {
    if (w.table == table.name()) {
      w.value = std::move(value);
      return ++w.version;
    }
  }
  staged_.push_back({table.name(), store_.version(table) + 1, std::move(value)});
  return staged_.back().version;
}

DocumentDef define_document(DocumentSpec spec) {
  DocumentDef def;
  def.spec_ = std::make_shared<const DocumentSpec>(std::move(spec));
  return def;
}

const DocumentSpec& DocumentDef::spec() const {
  if (!spec_) throw std::runtime_error("FORGED_DOCUMENT_DEF");
  return *spec_;
}

DocumentHandle open_document(Store& store, DocumentDef def) {
  DocumentHandle h;
  h.table_ = store.define_table("document:" + def.spec().name, def.spec().initial);
  h.definition_ = std::move(def);
  return h;
}

const Table& DocumentHandle::table() const {
  if (table_.name().empty()) throw std::runtime_error("INVALID_DOCUMENT_HANDLE");
  return table_;
}

Tx::Entry& Tx::entry(const DocumentHandle& h) {
  auto& table = h.table();
  if (aborted_) throw std::runtime_error("TX_ABORTED");
  for (auto& e : drafts_) {
    if (e.table.owner_ == table.owner_ && e.table.name() == table.name()) return e;
  }
  auto base = ctx_.read(table);
  return drafts_.emplace_back(Entry{table, base, base});
}

Value& Tx::draft(const DocumentHandle& h) { return entry(h).current; }

void Tx::put(const DocumentHandle& h, Value value) {
  auto& e = entry(h);
  e.current = std::move(value);
  e.retired = false;
}

void Tx::retire(const DocumentHandle& h) { entry(h).retired = true; }

Value Tx::get(const DocumentHandle& h) const {
  auto& table = h.table();
  for (auto& e : drafts_) {
    if (e.table.owner_ == table.owner_ && e.table.name() == table.name())
      return e.retired ? Value::null() : e.current;
  }
  return ctx_.read(table);
}

void Tx::stage() {
  if (aborted_) return;
  for (auto& e : drafts_) {
    if (e.retired) e.current = Value::null();
    if (canonical_string(e.base) != canonical_string(e.current))
      ctx_.write(e.table, std::move(e.current));
  }
}

detail::Backend& Store::backend() const { return *impl_->backend; }

}  // namespace zeta::framework::objects
