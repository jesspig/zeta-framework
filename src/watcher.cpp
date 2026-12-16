#include "zeta/framework/watcher.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <thread>
#include <utility>

namespace zeta::framework {

const char* file_change_kind_name(FileChangeKind kind) {
  switch (kind) {
    case FileChangeKind::Created: return "created";
    case FileChangeKind::Modified: return "modified";
    case FileChangeKind::Deleted: return "deleted";
  }
  return "unknown";
}

namespace {

using Snapshot = std::map<std::string, FileWatcher::Stamp>;

Snapshot snapshot(const std::string& directory) {
  Snapshot out;
  std::error_code ec;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(directory, ec)) {
    if (ec) break;
    std::error_code type_ec;
    if (!entry.is_regular_file(type_ec) || type_ec) continue;
    FileWatcher::Stamp stamp;
    stamp.size = entry.file_size(type_ec);
    if (type_ec) continue;
    const auto modified = entry.last_write_time(type_ec);
    if (type_ec) continue;
    stamp.modified_ticks =
        static_cast<std::int64_t>(modified.time_since_epoch().count());
    out[entry.path().generic_string()] = stamp;
  }
  return out;
}

}  // namespace

FileWatcher::FileWatcher() = default;

FileWatcher::~FileWatcher() { stop(); }

bool FileWatcher::start(std::string directory, FileChangeHandler handler,
                        int interval_ms) {
  stop();
  if (handler == nullptr) return false;
  std::error_code ec;
  if (!std::filesystem::is_directory(directory, ec)) return false;
  directory_ = std::move(directory);
  handler_ = std::move(handler);
  interval_ms_ = interval_ms < 1 ? 1 : interval_ms;
  // Baseline is taken synchronously so files created after start()
  // returns are always reported as Created.
  initial_snapshot_ = snapshot(directory_);
  stop_requested_.store(false);
  running_.store(true);
  thread_ = std::thread([this] { loop(); });
  return true;
}

void FileWatcher::stop() {
  stop_requested_.store(true);
  if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
  running_.store(false);
}

std::vector<std::exception_ptr> FileWatcher::errors() const {
  std::lock_guard lock(error_mu_);
  return errors_;
}

void FileWatcher::loop() {
  auto previous = std::move(initial_snapshot_);
  initial_snapshot_.clear();
  while (!stop_requested_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms_));
    if (stop_requested_.load()) break;
    Snapshot current;
    try {
      current = snapshot(directory_);
    } catch (...) {
      std::lock_guard lock(error_mu_);
      errors_.push_back(std::current_exception());
      continue;
    }
    std::vector<FileChange> events;
    for (const auto& kv : current) {
      auto it = previous.find(kv.first);
      if (it == previous.end()) {
        events.push_back(FileChange{FileChangeKind::Created, kv.first});
      } else if (it->second != kv.second) {
        events.push_back(FileChange{FileChangeKind::Modified, kv.first});
      }
    }
    for (const auto& kv : previous) {
      if (current.find(kv.first) == current.end()) {
        events.push_back(FileChange{FileChangeKind::Deleted, kv.first});
      }
    }
    previous = std::move(current);
    if (!events.empty() && handler_ != nullptr) {
      try {
        handler_(events);
      } catch (...) {
        std::lock_guard lock(error_mu_);
        errors_.push_back(std::current_exception());
      }
    }
  }
}

}  // namespace zeta::framework
