#pragma once

// Extension loader (IF-02 + IF-03 host side): manifest registry with
// the five load states, in-process loading with digest and directory
// gates, by-name ABI resolution with version negotiation, layered
// init gating, and quiet-confirmed unload.
//
// Load states (the five): Discovered (registered, not loaded),
// Loaded (library held, init pending), Active (init completed and
// serving), Skipped (gate or variant produced no load), Failed
// (a gate or a load step failed). A record whose in-process init is
// deferred by the C++ init-level extension (see
// docs/translation-alignment.md, F-08) stays Loaded with
// needs_restart and init_deferred set, until raise_init_level lets
// init proceed. An ABI version the host does not accept fails with
// VERSION_MISMATCH instead of deferring. Lower-level detail lives
// in LoadRecord::reason.

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/framework/contribution.hpp"
#include "zeta/framework/extension_abi.h"
#include "zeta/framework/extension_policy.hpp"
#include "zeta/framework/manifest.hpp"

namespace zeta::framework {

struct LoadRecord {
  std::string id;
  LoadState state = LoadState::Discovered;
  std::string reason;
  std::string error_code;
  bool has_manifest = false;
  Manifest manifest;
  std::string manifest_dir;
  std::optional<LibraryVariant> variant;
  std::string library_path;
  bool needs_restart = false;
  bool init_deferred = false;
  bool sandboxed = false;
  bool initialized = false;
  std::uint32_t plugin_abi_version = 0;
  bool abi_via_alias = false;
};

struct LoadOutcome {
  bool ok = false;
  std::optional<LoadRecord> record;
  std::string error_code;
  std::string message;
};

// Exact-match ABI acceptance: only the host ABI version is accepted.
inline bool accepts_extension_abi(std::uint32_t version) {
  return version == ZETA_HOST_EXTENSION_ABI_VERSION;
}

struct UnloadOutcome {
  bool ok = false;
  std::string message;
};

// RAII outstanding-call counter for one loaded extension. While any
// token lives, unload refuses to dlclose after its timeout.
class CallToken {
 public:
  CallToken() = default;
  explicit CallToken(std::shared_ptr<std::atomic<int>> counter)
      : counter_(std::move(counter)) {}
  CallToken(CallToken&& other) noexcept : counter_(std::move(other.counter_)) {}
  CallToken& operator=(CallToken&& other) noexcept {
    if (this != &other) {
      release();
      counter_ = std::move(other.counter_);
    }
    return *this;
  }
  CallToken(const CallToken&) = delete;
  CallToken& operator=(const CallToken&) = delete;
  ~CallToken() { release(); }
  bool valid() const { return counter_ != nullptr; }

 private:
  void release() {
    if (counter_ != nullptr) {
      counter_->fetch_sub(1);
      counter_.reset();
    }
  }
  std::shared_ptr<std::atomic<int>> counter_;
};

class ExtensionLoader {
 public:
  ExtensionLoader(std::vector<std::string> host_tags,
                  std::vector<std::string> host_include = {},
                  std::vector<std::string> host_exclude = {},
                  std::vector<std::string> allowed_library_dirs = {},
                  ExtensionReviewConfig review_policy = {});
  ~ExtensionLoader();
  ExtensionLoader(const ExtensionLoader&) = delete;
  ExtensionLoader& operator=(const ExtensionLoader&) = delete;

  std::vector<LoadRecord> scan_directory(const std::string& dir);
  LoadRecord register_manifest_file(const std::string& path);
  LoadRecord register_manifest(Manifest manifest, std::string manifest_dir);
  // Deterministic duplicate handling: registering an id that is
  // already registered (loaded or not) fails without overwriting the
  // existing record or its diagnostics.
  LoadOutcome register_manifest_outcome(Manifest manifest,
                                        std::string manifest_dir);

  void set_review_policy(ExtensionReviewConfig config);
  ExtensionReviewConfig review_policy() const;

  LoadOutcome load_in_process(const std::string& id);
  // Raises the host init level; initializes loaded extensions whose
  // required level is now met. Returns true when at least one pending
  // extension was initialized by this call.
  bool raise_init_level(InitLevel level);
  InitLevel init_level() const { return host_level_; }

  void set_log_handler(
      std::function<void(int level, const std::string& category,
                         const std::string& message)> handler) {
    log_handler_ = std::move(handler);
  }
  ContributionRegistry& contributions() { return contributions_; }
  const ContributionRegistry& contributions() const { return contributions_; }

  UnloadOutcome unload(const std::string& id, int timeout_ms);
  CallToken begin_call(const std::string& id);

  std::optional<LoadRecord> record(const std::string& id) const;
  std::vector<LoadRecord> records() const;
  std::vector<LoadRecord> records_in_state(LoadState state) const;

 private:
  struct LoadedLibrary {
    void* handle = nullptr;
    std::string path;
    std::shared_ptr<std::atomic<int>> outstanding =
        std::make_shared<std::atomic<int>>(0);
    struct HostCtx {
      ExtensionLoader* loader = nullptr;
      std::string owner_id;
    };
    std::unique_ptr<HostCtx> host_ctx;
    zeta_host_services services{};
    using AbiVersionFn = std::uint32_t (*)();
    using InitFn = int (*)(const zeta_host_services*);
    using ShutdownFn = int (*)();
    AbiVersionFn abi_version_fn = nullptr;
    InitFn init_fn = nullptr;
    ShutdownFn shutdown_fn = nullptr;
    std::uint32_t required_level = 0;
    bool initialized = false;
    bool closing = false;
  };

  static int register_callback(void* ctx, const char* kind, const char* name,
                               const char* payload_json, char* error_buffer,
                               std::size_t error_capacity);
  static void log_callback(void* ctx, int level, const char* category,
                           const char* message);
  static void* alloc_callback(void* ctx, std::size_t size);
  static void free_callback(void* ctx, void* ptr);
  bool initialize_loaded(const std::string& id, LoadedLibrary& library,
                         std::string& message);
  void close_library(LoadedLibrary& library);
  void dispatch_log(int level, const std::string& category,
                    const std::string& message);
  const zeta_host_services* make_services(LoadedLibrary& library,
                                          const std::string& owner_id);

  std::vector<std::string> host_tags_;
  std::vector<std::string> host_include_;
  std::vector<std::string> host_exclude_;
  std::vector<std::string> allowed_dirs_;
  InitLevel host_level_ = InitLevel::Bootstrap;
  ExtensionReviewConfig policy_;
  ContributionRegistry contributions_;
  std::map<std::string, LoadRecord> records_;
  std::map<std::string, std::shared_ptr<LoadedLibrary>> loaded_;
  std::function<void(int, const std::string&, const std::string&)> log_handler_;
  mutable std::mutex mu_;
};

}  // namespace zeta::framework