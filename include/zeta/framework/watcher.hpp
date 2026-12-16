#pragma once

// Self-written file watcher: polling snapshots built on
// std::filesystem, reporting created / modified / deleted files under
// a directory (recursively). Callbacks run on the watcher thread.

#include <atomic>
#include <exception>
#include <mutex>
#include <cstdint>
#include <map>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace zeta::framework {

enum class FileChangeKind { Created, Modified, Deleted };

const char* file_change_kind_name(FileChangeKind kind);

struct FileChange {
  FileChangeKind kind;
  std::string path;
};

using FileChangeHandler = std::function<void(const std::vector<FileChange>&)>;

class FileWatcher {
 public:
  FileWatcher();
  ~FileWatcher();
  FileWatcher(const FileWatcher&) = delete;
  FileWatcher& operator=(const FileWatcher&) = delete;

  // Starts watching directory. Returns false when the directory does
  // not exist or a handler is empty. Restarting replaces the watch.
  bool start(std::string directory, FileChangeHandler handler,
             int interval_ms = 100);
  void stop();
  std::vector<std::exception_ptr> errors() const;
  bool running() const { return running_.load(); }

  // Implementation detail shared with the snapshot helper.
  struct Stamp {
    std::int64_t modified_ticks = 0;
    std::uintmax_t size = 0;
    bool operator==(const Stamp& other) const {
      return modified_ticks == other.modified_ticks && size == other.size;
    }
    bool operator!=(const Stamp& other) const { return !(*this == other); }
  };

 private:
  void loop();
  mutable std::mutex error_mu_;
  std::vector<std::exception_ptr> errors_;
  std::string directory_;
  FileChangeHandler handler_;
  int interval_ms_ = 100;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::map<std::string, Stamp> initial_snapshot_;
};

}  // namespace zeta::framework