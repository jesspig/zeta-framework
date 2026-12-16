#include "zeta/framework/loader.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

#include "dynamic_library.hpp"
#include "sha256.hpp"

namespace zeta::framework {
namespace {

namespace fs = std::filesystem;

std::optional<std::string> read_file(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::string content((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  return content;
}

fs::path canonicalish(const fs::path& path) {
  std::error_code ec;
  fs::path out = fs::weakly_canonical(path, ec);
  return ec ? path : out;
}

bool within_dir(const fs::path& candidate, const fs::path& base) {
  std::string c = canonicalish(candidate).generic_string();
  std::string b = canonicalish(base).generic_string();
  if (c == b) return true;
  if (!b.empty() && b.back() != '/') b.push_back('/');
  return c.rfind(b, 0) == 0;
}

std::string lower_ascii(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return text;
}

LoadOutcome failure(const std::string& id, LoadRecord record,
                    const std::string& code, std::string message) {
  record.reason = message;
  record.error_code = code;
  LoadOutcome outcome;
  outcome.ok = false;
  outcome.record = record;
  outcome.error_code = code;
  outcome.message = std::move(message);
  (void)id;
  return outcome;
}

}  // namespace

ExtensionLoader::ExtensionLoader(std::vector<std::string> host_tags,
                                 std::vector<std::string> host_include,
                                 std::vector<std::string> host_exclude,
                                 std::vector<std::string> allowed_library_dirs,
                                 ExtensionReviewConfig review_policy)
    : host_tags_(std::move(host_tags)),
      host_include_(std::move(host_include)),
      host_exclude_(std::move(host_exclude)),
      allowed_dirs_(std::move(allowed_library_dirs)),
      policy_(std::move(review_policy)) {
  contributions_.set_limits(policy_.limits);
}

ExtensionLoader::~ExtensionLoader() {
  for (auto& entry : loaded_) {
    LoadedLibrary& library = *entry.second;
    if (library.initialized && library.shutdown_fn != nullptr) {
      try {
        library.shutdown_fn();
      } catch (...) {
      }
    }
    close_library(library);
  }
  loaded_.clear();
}

void ExtensionLoader::close_library(LoadedLibrary& library) {
  detail::close_library_handle(library.handle);
  library.handle = nullptr;
}

void ExtensionLoader::dispatch_log(int level, const std::string& category,
                                   const std::string& message) {
  if (log_handler_) log_handler_(level, category, message);
}

int ExtensionLoader::register_callback(void* ctx, const char* kind,
                                       const char* name,
                                       const char* payload_json,
                                       char* error_buffer,
                                       std::size_t error_capacity) {
  auto* host_ctx = static_cast<LoadedLibrary::HostCtx*>(ctx);
  if (host_ctx == nullptr || host_ctx->loader == nullptr) return -1;
  auto result = host_ctx->loader->contributions_.register_unchecked(
      kind != nullptr ? kind : "", name != nullptr ? name : "",
      payload_json != nullptr ? payload_json : "", host_ctx->owner_id);
  if (result.accepted) return 0;
  if (error_buffer != nullptr && error_capacity > 0) {
    std::snprintf(error_buffer, error_capacity, "%s",
                  result.error.c_str());
  }
  return -1;
}

void ExtensionLoader::log_callback(void* ctx, int level, const char* category,
                                   const char* message) {
  auto* host_ctx = static_cast<LoadedLibrary::HostCtx*>(ctx);
  if (host_ctx == nullptr || host_ctx->loader == nullptr) return;
  host_ctx->loader->dispatch_log(level, category != nullptr ? category : "",
                                 message != nullptr ? message : "");
}

void* ExtensionLoader::alloc_callback(void* ctx, std::size_t size) {
  (void)ctx;
  return std::malloc(size == 0 ? 1 : size);
}

void ExtensionLoader::free_callback(void* ctx, void* ptr) {
  (void)ctx;
  std::free(ptr);
}

const zeta_host_services* ExtensionLoader::make_services(
    LoadedLibrary& library, const std::string& owner_id) {
  library.host_ctx = std::make_unique<LoadedLibrary::HostCtx>();
  library.host_ctx->loader = this;
  library.host_ctx->owner_id = owner_id;
  library.services = zeta_host_services{};
  library.services.abi_version = ZETA_HOST_EXTENSION_ABI_VERSION;
  library.services.host_init_level =
      static_cast<std::uint32_t>(host_level_);
  library.services.ctx = library.host_ctx.get();
  library.services.register_contribution = &ExtensionLoader::register_callback;
  library.services.log = &ExtensionLoader::log_callback;
  library.services.alloc = &ExtensionLoader::alloc_callback;
  library.services.free_memory = &ExtensionLoader::free_callback;
  return &library.services;
}

bool ExtensionLoader::initialize_loaded(const std::string& id,
                                        LoadedLibrary& library,
                                        std::string& message) {
  (void)id;
  // host_init_level is stamped by callers under mu_ before init.
  int rc = -1;
  try {
    rc = library.init_fn(&library.services);
  } catch (...) {
    message = "exception crossed the extension boundary during init";
    return false;
  }
  if (rc != 0) {
    message = "extension init returned " + std::to_string(rc);
    return false;
  }
  library.initialized = true;
  return true;
}

void ExtensionLoader::set_review_policy(ExtensionReviewConfig config) {
  {
    const std::lock_guard<std::mutex> lock(mu_);
    policy_ = config;
  }
  contributions_.set_limits(config.limits);
}

ExtensionReviewConfig ExtensionLoader::review_policy() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return policy_;
}

std::vector<LoadRecord> ExtensionLoader::scan_directory(const std::string& dir) {
  std::vector<LoadRecord> created;
  std::error_code ec;
  std::vector<fs::path> files;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (ec) break;
    if (!entry.is_regular_file(ec) || ec) continue;
    if (lower_ascii(entry.path().extension().string()) == ".json") {
      files.push_back(entry.path());
    }
  }
  std::sort(files.begin(), files.end());
  for (const auto& file : files) {
    created.push_back(register_manifest_file(file.string()));
  }
  return created;
}

LoadRecord ExtensionLoader::register_manifest_file(const std::string& path) {
  const fs::path file_path(path);
  const std::string stem = file_path.stem().string();
  auto text = read_file(file_path);
  if (!text.has_value()) {
    LoadRecord record;
    record.id = stem;
    record.state = LoadState::Failed;
    record.reason = "manifest file cannot be read";
    record.error_code = "E-LOAD-01";
    record.manifest_dir = file_path.parent_path().string();
    const std::lock_guard<std::mutex> lock(mu_);
    auto existing = records_.find(record.id);
    if (existing != records_.end()) return existing->second;
    records_[record.id] = record;
    return record;
  }
  auto parsed = parse_manifest(*text);
  if (!parsed.ok()) {
    LoadRecord record;
    record.id = stem;
    record.state = LoadState::Failed;
    record.reason = parsed.error.value_or("manifest parse failed");
    record.error_code = "E-LOAD-01";
    record.manifest_dir = file_path.parent_path().string();
    const std::lock_guard<std::mutex> lock(mu_);
    auto existing = records_.find(record.id);
    if (existing != records_.end()) return existing->second;
    records_[record.id] = record;
    return record;
  }
  return register_manifest(*parsed.manifest,
                           file_path.parent_path().generic_string());
}

LoadOutcome ExtensionLoader::register_manifest_outcome(
    Manifest manifest, std::string manifest_dir) {
  const std::lock_guard<std::mutex> lock(mu_);
  auto existing_it = records_.find(manifest.id);
  if (existing_it != records_.end()) {
    LoadOutcome outcome;
    outcome.ok = false;
    outcome.record = existing_it->second;
    outcome.error_code = "E-LOAD-01";
    outcome.message = "duplicate extension registration: " + manifest.id;
    return outcome;
  }
  LoadRecord record;
  record.id = manifest.id;
  record.has_manifest = true;
  record.manifest_dir = std::move(manifest_dir);
  record.state = LoadState::Discovered;
  const GateDecision gate =
      evaluate_gate(manifest, host_include_, host_exclude_);
  if (gate == GateDecision::SkipExcluded) {
    record.state = LoadState::Skipped;
    record.reason = "excluded by manifest or host exclude patterns";
    record.error_code = "E-LOAD-01";
  } else if (gate == GateDecision::SkipNotIncluded) {
    record.state = LoadState::Skipped;
    record.reason = "not matched by include patterns";
    record.error_code = "E-LOAD-01";
  } else {
    auto selection = select_variant(manifest, host_tags_);
    if (!selection.matched) {
      record.state = LoadState::Skipped;
      record.reason = "no library variant matches host tags";
      record.error_code = "E-LOAD-01";
    } else {
      record.variant = selection.variant;
    }
  }
  record.manifest = std::move(manifest);
  records_[record.id] = record;
  LoadOutcome outcome;
  outcome.ok = true;
  outcome.record = record;
  return outcome;
}

LoadRecord ExtensionLoader::register_manifest(Manifest manifest,
                                              std::string manifest_dir) {
  auto outcome = register_manifest_outcome(std::move(manifest),
                                           std::move(manifest_dir));
  return outcome.record.value_or(LoadRecord{});
}

LoadOutcome ExtensionLoader::load_in_process(const std::string& id) {
  std::shared_ptr<LoadedLibrary> loaded;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    auto record_it = records_.find(id);
    if (record_it == records_.end()) {
      LoadOutcome outcome;
      outcome.ok = false;
      outcome.error_code = "E-LOAD-01";
      outcome.message = "unknown extension id: " + id;
      return outcome;
    }
    LoadRecord& record = record_it->second;
    if (loaded_.contains(id)) {
      LoadOutcome outcome;
      outcome.ok = false;
      outcome.record = record;
      outcome.error_code = "E-LOAD-01";
      outcome.message = "already loaded (PLUGIN_ALREADY_INSTALLED): " + id;
      return outcome;
    }
    if (record.state == LoadState::Skipped ||
        record.state == LoadState::Failed) {
      LoadOutcome outcome;
      outcome.ok = false;
      outcome.record = record;
      outcome.error_code = record.error_code;
      outcome.message = record.reason;
      return outcome;
    }
    if (!record.variant.has_value()) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-LOAD-01", "no library variant selected");
    }

    fs::path library_path(record.variant->library);
    if (library_path.is_relative()) {
      library_path = fs::path(record.manifest_dir) / library_path;
    }
    std::error_code ec;
    if (!fs::is_regular_file(library_path, ec)) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-LOAD-01",
                     "library file not found: " +
                         library_path.generic_string());
    }
    bool allowed = within_dir(library_path, fs::path(record.manifest_dir));
    if (!allowed) {
      for (const auto& dir : allowed_dirs_) {
        if (within_dir(library_path, fs::path(dir))) {
          allowed = true;
          break;
        }
      }
    }
    if (!allowed) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-LOAD-02",
                     "library is outside the manifest directory: " +
                         library_path.generic_string());
    }
    if (!record.variant->sha256.empty()) {
      auto expected_hex = parse_digest_hex(record.variant->sha256);
      if (!expected_hex.has_value()) {
        record.state = LoadState::Failed;
        return failure(id, record, "E-LOAD-02",
                       "invalid digest format: expected sha256:<64 lowercase hex>");
      }
      auto bytes = read_file(library_path);
      if (!bytes.has_value()) {
        record.state = LoadState::Failed;
        return failure(id, record, "E-LOAD-02",
                       "library cannot be read for digest check");
      }
      const std::string actual = detail::sha256_hex(*bytes);
      if (actual != *expected_hex) {
        record.state = LoadState::Failed;
        return failure(id, record, "E-LOAD-02",
                       "library sha256 mismatch: manifest expects " +
                           *expected_hex + " got " + actual);
      }
    }
    {
      ExtensionPolicyInput input;
      input.origin = policy_.origin;
      input.capabilities = record.manifest.capabilities;
      input.allowed_capabilities = policy_.allowed_capabilities;
      input.trusted = policy_.trusted;
      input.digest_required = policy_.digest_required;
      input.digest_present = !record.variant->sha256.empty();
      input.untrusted = policy_.untrusted;
      const ExtensionPolicyResult review = review_extension(input);
      if (review.decision == PolicyDecision::Deny) {
        record.state = LoadState::Failed;
        return failure(id, record, "E-LOAD-02",
                       "extension review denied: " + review.reason);
      }
      if (review.decision == PolicyDecision::AllowSandboxed) {
        record.sandboxed = true;
        record.state = LoadState::Failed;
        return failure(id, record, "E-LOAD-02",
                       "extension diverted to sandbox track: " +
                           review.reason);
      }
    }

    detail::DynamicLibrary library;
    if (!library.open(library_path.generic_string())) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-LOAD-02",
                     "library cannot be loaded: " + library.error());
    }
    auto resolve = [&](const char* name) { return library.symbol(name); };
    LoadedLibrary::AbiVersionFn abi_fn = nullptr;
    bool via_alias = false;
    if (void* sym = resolve("zeta_ext_abi_version")) {
      abi_fn = reinterpret_cast<LoadedLibrary::AbiVersionFn>(sym);
    } else if (void* sym = resolve("zeta_ext_version")) {
      abi_fn = reinterpret_cast<LoadedLibrary::AbiVersionFn>(sym);
      via_alias = true;
    }
    if (abi_fn == nullptr) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-ABI-01",
                     "library exports no abi version symbol (current or deprecated alias)");
    }
    void* init_sym = resolve("zeta_ext_init");
    if (init_sym == nullptr) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-ABI-01",
                     "library exports no zeta_ext_init");
    }
    std::uint32_t plugin_abi = 0;
    try {
      plugin_abi = abi_fn();
    } catch (...) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-ABI-01",
                     "exception in abi version query");
    }
    record.plugin_abi_version = plugin_abi;
    record.abi_via_alias = via_alias;
    if (!accepts_extension_abi(plugin_abi)) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-ABI-01",
                     "VERSION_MISMATCH: extension abi " +
                         std::to_string(plugin_abi) +
                         " is not accepted by host [1]");
    }

    loaded = std::make_shared<LoadedLibrary>();
    loaded->path = library_path.generic_string();
    loaded->abi_version_fn = abi_fn;
    loaded->init_fn = reinterpret_cast<LoadedLibrary::InitFn>(init_sym);
    if (void* sym = resolve("zeta_ext_shutdown")) {
      loaded->shutdown_fn =
          reinterpret_cast<LoadedLibrary::ShutdownFn>(sym);
    }
    if (void* sym = resolve("zeta_ext_required_init_level")) {
      auto level_fn = reinterpret_cast<LoadedLibrary::AbiVersionFn>(sym);
      try {
        loaded->required_level = level_fn();
      } catch (...) {
        loaded->required_level = 0;
      }
    }
    loaded->handle = library.release_handle();
    make_services(*loaded, id);
    record.library_path = loaded->path;
    record.state = LoadState::Loaded;

    if (loaded->required_level >
        static_cast<std::uint32_t>(host_level_)) {
      loaded_.emplace(id, loaded);
      record.needs_restart = true;
      record.init_deferred = true;
      record.reason = "requires init level " +
                      std::to_string(loaded->required_level) +
                      " but host is at " +
                      std::to_string(static_cast<std::uint32_t>(host_level_)) +
                      "; init deferred by level gate";
      LoadOutcome outcome;
      outcome.ok = true;
      outcome.record = record;
      return outcome;
    }
  }
  // Plugin init runs outside mu_ so callbacks may re-enter loader
  // queries without self-locking; the result is committed atomically.
  std::string message;
  if (!initialize_loaded(id, *loaded, message)) {
    contributions_.unregister_owner(id);
    close_library(*loaded);
    const std::lock_guard<std::mutex> lock(mu_);
    auto record_it = records_.find(id);
    if (record_it != records_.end()) {
      record_it->second.state = LoadState::Failed;
      record_it->second.initialized = false;
      record_it->second.init_deferred = false;
      return failure(id, record_it->second, "E-ABI-01", message);
    }
    LoadOutcome outcome;
    outcome.ok = false;
    outcome.error_code = "E-ABI-01";
    outcome.message = message;
    return outcome;
  }
  {
    const std::lock_guard<std::mutex> lock(mu_);
    auto record_it = records_.find(id);
    if (record_it == records_.end()) {
      close_library(*loaded);
      LoadOutcome outcome;
      outcome.ok = false;
      outcome.error_code = "E-LOAD-01";
      outcome.message = "unknown extension id: " + id;
      return outcome;
    }
    if (loaded_.contains(id)) {
      close_library(*loaded);
      LoadOutcome outcome;
      outcome.ok = false;
      outcome.record = record_it->second;
      outcome.error_code = "E-LOAD-01";
      outcome.message = "already loaded (PLUGIN_ALREADY_INSTALLED): " + id;
      return outcome;
    }
    loaded_.emplace(id, loaded);
    record_it->second.initialized = true;
    record_it->second.state = LoadState::Active;
    record_it->second.needs_restart = false;
    record_it->second.init_deferred = false;
    record_it->second.reason.clear();
    LoadOutcome outcome;
    outcome.ok = true;
    outcome.record = record_it->second;
    return outcome;
  }
}

bool ExtensionLoader::raise_init_level(InitLevel level) {
  std::vector<std::pair<std::string, std::shared_ptr<LoadedLibrary>>> pending;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    if (level <= host_level_) return false;
    host_level_ = level;
    for (const auto& entry : loaded_) {
      auto record_it = records_.find(entry.first);
      if (record_it == records_.end()) continue;
      if (record_it->second.initialized) continue;
      if (!accepts_extension_abi(record_it->second.plugin_abi_version)) {
        continue;
      }
      if (entry.second->required_level >
          static_cast<std::uint32_t>(level)) {
        continue;
      }
      entry.second->services.host_init_level =
          static_cast<std::uint32_t>(level);
      pending.emplace_back(entry.first, entry.second);
    }
  }
  bool any = false;
  for (const auto& entry : pending) {
    const std::string& pending_id = entry.first;
    std::string message;
    const bool initialized =
        initialize_loaded(pending_id, *entry.second, message);
    const std::lock_guard<std::mutex> lock(mu_);
    auto loaded_it = loaded_.find(pending_id);
    auto record_it = records_.find(pending_id);
    if (loaded_it == loaded_.end() || loaded_it->second != entry.second ||
        record_it == records_.end()) {
      continue;
    }
    if (initialized) {
      record_it->second.initialized = true;
      record_it->second.state = LoadState::Active;
      record_it->second.needs_restart = false;
      record_it->second.init_deferred = false;
      record_it->second.reason.clear();
      any = true;
    } else {
      contributions_.unregister_owner(pending_id);
      close_library(*entry.second);
      loaded_.erase(loaded_it);
      record_it->second.state = LoadState::Failed;
      record_it->second.initialized = false;
      record_it->second.needs_restart = false;
      record_it->second.init_deferred = false;
      record_it->second.reason = message;
      record_it->second.error_code = "E-ABI-01";
    }
  }
  return any;
}

UnloadOutcome ExtensionLoader::unload(const std::string& id,
                                       int timeout_ms) {
  // The whole check-zero -> remove -> shutdown sequence runs in this
  // one critical section. begin_call needs mu_, so it cannot add a new
  // outstanding call after the zero check; once closing is set (or the
  // entry is removed) begin_call is refused. CallToken release only
  // touches the atomic counter, so waiting here cannot deadlock.
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = loaded_.find(id);
  if (it == loaded_.end()) {
    return UnloadOutcome{false,
                         "extension is not loaded in process: " + id};
  }
  std::shared_ptr<LoadedLibrary> library = it->second;
  library->closing = true;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
  while (library->outstanding->load() > 0) {
    if (std::chrono::steady_clock::now() >= deadline) {
      library->closing = false;
      return UnloadOutcome{
          false,
          "unload refused after quiet-confirmation timeout: " +
              std::to_string(library->outstanding->load()) +
              " call(s) still outstanding for " + id +
              "; library kept loaded"};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (library->initialized && library->shutdown_fn != nullptr) {
    try {
      library->shutdown_fn();
    } catch (...) {
    }
  }
  library->initialized = false;
  contributions_.unregister_owner(id);
  close_library(*library);
  loaded_.erase(id);
  auto record_it = records_.find(id);
  if (record_it != records_.end()) {
    record_it->second.state = LoadState::Discovered;
    record_it->second.reason = "unloaded";
    record_it->second.error_code.clear();
    record_it->second.needs_restart = false;
    record_it->second.init_deferred = false;
    record_it->second.sandboxed = false;
    record_it->second.initialized = false;
  }
  return UnloadOutcome{true, "unloaded"};
}

CallToken ExtensionLoader::begin_call(const std::string& id) {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = loaded_.find(id);
  if (it == loaded_.end() || it->second->closing) return CallToken{};
  it->second->outstanding->fetch_add(1);
  return CallToken(it->second->outstanding);
}

std::optional<LoadRecord> ExtensionLoader::record(const std::string& id) const {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = records_.find(id);
  if (it == records_.end()) return std::nullopt;
  return it->second;
}

std::vector<LoadRecord> ExtensionLoader::records() const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<LoadRecord> out;
  out.reserve(records_.size());
  for (const auto& kv : records_) out.push_back(kv.second);
  return out;
}

std::vector<LoadRecord> ExtensionLoader::records_in_state(LoadState state) const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<LoadRecord> out;
  for (const auto& kv : records_) {
    if (kv.second.state == state) out.push_back(kv.second);
  }
  return out;
}

}  // namespace zeta::framework