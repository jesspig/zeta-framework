#include "zeta/framework/store.hpp"

#include <algorithm>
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
