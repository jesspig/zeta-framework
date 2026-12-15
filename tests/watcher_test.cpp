#include "test_framework.hpp"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include "zeta/framework/watcher.hpp"

using namespace zeta::framework;

namespace {

struct Collector {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<FileChange> events;

  FileChangeHandler handler() {
    return [this](const std::vector<FileChange>& batch) {
      std::lock_guard<std::mutex> lock(mu);
      events.insert(events.end(), batch.begin(), batch.end());
      cv.notify_all();
    };
  }

  bool wait_for(FileChangeKind kind, const std::string& needle,
                std::chrono::seconds timeout) {
    std::unique_lock<std::mutex> lock(mu);
    return cv.wait_for(lock, timeout, [&] {
      for (const auto& e : events) {
        if (e.kind == kind && e.path.find(needle) != std::string::npos) {
          return true;
        }
      }
      return false;
    });
  }
};

void write_file(const std::filesystem::path& path, const std::string& text) {
  std::ofstream out(path, std::ios::trunc);
  out << text;
}

}  // namespace

int main() {
  const auto dir =
      std::filesystem::temp_directory_path() / "zeta-framework-watcher-test";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);

  FileWatcher watcher;
  CHECK(!watcher.running());
  // Missing directory and empty handler are refused.
  Collector collector;
  CHECK(!watcher.start((dir / "does-not-exist").string(), collector.handler(), 10));
  CHECK(!watcher.start(dir.string(), FileChangeHandler{}, 10));
  CHECK(!watcher.running());

  CHECK(watcher.start(dir.string(), collector.handler(), 10));
  CHECK(watcher.running());

  const auto file_a = dir / "a.txt";
  write_file(file_a, "one");
  CHECK(collector.wait_for(FileChangeKind::Created, "a.txt", std::chrono::seconds(5)));

  write_file(file_a, "two-two-two");
  CHECK(collector.wait_for(FileChangeKind::Modified, "a.txt", std::chrono::seconds(5)));

  // Nested files are seen through recursion.
  const auto nested = dir / "sub";
  std::filesystem::create_directories(nested);
  write_file(nested / "b.txt", "nested");
  CHECK(collector.wait_for(FileChangeKind::Created, "b.txt", std::chrono::seconds(5)));

  std::filesystem::remove(file_a, ec);
  CHECK(collector.wait_for(FileChangeKind::Deleted, "a.txt", std::chrono::seconds(5)));

  watcher.stop();
  CHECK(!watcher.running());
  const std::size_t events_after_stop = [&] {
    std::lock_guard<std::mutex> lock(collector.mu);
    return collector.events.size();
  }();
  write_file(dir / "after-stop.txt", "x");
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  const std::size_t events_later = [&] {
    std::lock_guard<std::mutex> lock(collector.mu);
    return collector.events.size();
  }();
  CHECK_EQ(events_later, events_after_stop);

  // Restarting a stopped watcher works and sees a fresh baseline.
  CHECK(watcher.start(dir.string(), collector.handler(), 10));
  write_file(dir / "again.txt", "y");
  CHECK(collector.wait_for(FileChangeKind::Created, "again.txt", std::chrono::seconds(5)));
  watcher.stop();

  std::filesystem::remove_all(dir, ec);
  return zftest::finish();
}
