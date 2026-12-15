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
                                 std::vector<std::string> allowed_library_dirs)
    : host_tags_(std::move(host_tags)),
      host_include_(std::move(host_include)),
      host_exclude_(std::move(host_exclude)),
      allowed_dirs_(std::move(allowed_library_dirs)) {}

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
  library.services.host_init_level = static_cast<std::uint32_t>(host_level_);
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
    records_[record.id] = record;
    return record;
  }
  return register_manifest(*parsed.manifest,
                           file_path.parent_path().generic_string());
}

LoadRecord ExtensionLoader::register_manifest(Manifest manifest,
                                              std::string manifest_dir) {
  const std::lock_guard<std::mutex> lock(mu_);
  if (loaded_.contains(manifest.id)) {
    return records_.at(manifest.id);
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
  return record;
}

LoadOutcome ExtensionLoader::load_in_process(const std::string& id) {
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
    outcome.ok = true;
    outcome.record = record;
    return outcome;
  }
  if (record.state == LoadState::Skipped || record.state == LoadState::Failed) {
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
                   "library file not found: " + library_path.generic_string());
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
    auto bytes = read_file(library_path);
    if (!bytes.has_value()) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-LOAD-02", "library cannot be read for digest check");
    }
    const std::string actual = detail::sha256_hex(*bytes);
    if (actual != lower_ascii(record.variant->sha256)) {
      record.state = LoadState::Failed;
      return failure(id, record, "E-LOAD-02",
                     "library sha256 mismatch: manifest expects " +
                         lower_ascii(record.variant->sha256) + " got " + actual);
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
    return failure(id, record, "E-ABI-01", "library exports no zeta_ext_init");
  }
  std::uint32_t plugin_abi = 0;
  try {
    plugin_abi = abi_fn();
  } catch (...) {
    record.state = LoadState::Failed;
    return failure(id, record, "E-ABI-01", "exception in abi version query");
  }
  record.plugin_abi_version = plugin_abi;
  record.abi_via_alias = via_alias;
  if (plugin_abi > ZETA_HOST_EXTENSION_ABI_VERSION) {
    record.state = LoadState::Failed;
    return failure(id, record, "E-ABI-01",
                   "extension abi " + std::to_string(plugin_abi) +
                       " is newer than host abi " +
                       std::to_string(ZETA_HOST_EXTENSION_ABI_VERSION));
  }

  auto loaded = std::make_shared<LoadedLibrary>();
  loaded->path = library_path.generic_string();
  loaded->abi_version_fn = abi_fn;
  loaded->init_fn = reinterpret_cast<LoadedLibrary::InitFn>(init_sym);
  if (void* sym = resolve("zeta_ext_shutdown")) {
    loaded->shutdown_fn = reinterpret_cast<LoadedLibrary::ShutdownFn>(sym);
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
  loaded_.emplace(id, loaded);
  record.library_path = loaded->path;
  record.state = LoadState::Loaded;

  if (plugin_abi < ZETA_HOST_EXTENSION_ABI_VERSION) {
    record.needs_restart = true;
    record.reason =
        "extension abi " + std::to_string(plugin_abi) +
        " is below host abi " + std::to_string(ZETA_HOST_EXTENSION_ABI_VERSION) +
        "; needs restart with a newer host";
    LoadOutcome outcome;
    outcome.ok = true;
    outcome.record = record;
    return outcome;
  }
  if (loaded->required_level >
      static_cast<std::uint32_t>(host_level_)) {
    record.needs_restart = true;
    record.reason = "requires init level " +
                    std::to_string(loaded->required_level) +
                    " but host is at " +
                    std::to_string(static_cast<std::uint32_t>(host_level_)) +
                    "; init deferred (needs-restart)";
    LoadOutcome outcome;
    outcome.ok = true;
    outcome.record = record;
    return outcome;
  }
  std::string message;
  if (!initialize_loaded(id, *loaded, message)) {
    contributions_.unregister_owner(id);
    close_library(*loaded);
    loaded_.erase(id);
    record.state = LoadState::Failed;
    record.initialized = false;
    return failure(id, record, "E-ABI-01", message);
  }
  record.initialized = true;
  record.state = LoadState::Active;
  record.needs_restart = false;
  record.reason.clear();
  LoadOutcome outcome;
  outcome.ok = true;
  outcome.record = record;
  return outcome;
}

bool ExtensionLoader::raise_init_level(InitLevel level) {
  const std::lock_guard<std::mutex> lock(mu_);
  if (level <= host_level_) return false;
  host_level_ = level;
  bool any = false;
  std::vector<std::string> pending;
  for (const auto& entry : loaded_) {
    auto record_it = records_.find(entry.first);
    if (record_it == records_.end()) continue;
    if (record_it->second.initialized) continue;
    if (record_it->second.plugin_abi_version <
        ZETA_HOST_EXTENSION_ABI_VERSION) {
      continue;
    }
    if (entry.second->required_level >
        static_cast<std::uint32_t>(level)) {
      continue;
    }
    pending.push_back(entry.first);
  }
  for (const auto& pending_id : pending) {
    auto loaded_it = loaded_.find(pending_id);
    auto record_it = records_.find(pending_id);
    if (loaded_it == loaded_.end() || record_it == records_.end()) continue;
    std::string message;
    if (initialize_loaded(pending_id, *loaded_it->second, message)) {
      record_it->second.initialized = true;
      record_it->second.state = LoadState::Active;
      record_it->second.needs_restart = false;
      record_it->second.reason.clear();
      any = true;
    } else {
      contributions_.unregister_owner(pending_id);
      close_library(*loaded_it->second);
      loaded_.erase(loaded_it);
      record_it->second.state = LoadState::Failed;
      record_it->second.initialized = false;
      record_it->second.needs_restart = false;
      record_it->second.reason = message;
      record_it->second.error_code = "E-ABI-01";
    }
  }
  return any;
}

UnloadOutcome ExtensionLoader::unload(const std::string& id, int timeout_ms) {
  std::shared_ptr<LoadedLibrary> library;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    auto it = loaded_.find(id);
    if (it == loaded_.end()) {
      return UnloadOutcome{false, "extension is not loaded in process: " + id};
    }
    library = it->second;
  }
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
  while (library->outstanding->load() > 0) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return UnloadOutcome{false,
                           "unload refused after quiet-confirmation timeout: " +
                               std::to_string(library->outstanding->load()) +
                               " call(s) still outstanding for " + id +
                               "; library kept loaded"};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const std::lock_guard<std::mutex> lock(mu_);
  auto record_it = records_.find(id);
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
  if (record_it != records_.end()) {
    record_it->second.state = LoadState::Discovered;
    record_it->second.reason = "unloaded";
    record_it->second.error_code.clear();
    record_it->second.needs_restart = false;
    record_it->second.initialized = false;
  }
  return UnloadOutcome{true, "unloaded"};
}

CallToken ExtensionLoader::begin_call(const std::string& id) {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = loaded_.find(id);
  if (it == loaded_.end()) return CallToken{};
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