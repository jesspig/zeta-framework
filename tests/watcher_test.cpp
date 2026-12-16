#include "test_framework.hpp"

#include <chrono>
#include <future>
#include "zeta/framework/hmr.hpp"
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
  // Reserve a fresh directory atomically. Other test processes may be
  // watching the same temporary root at the same time.
  const auto root = std::filesystem::temp_directory_path();
  const auto seed = std::chrono::steady_clock::now().time_since_epoch().count();
  std::filesystem::path dir;
  std::error_code ec;
  for (unsigned i = 0; i < 64; ++i) {
    auto candidate = root / ("zeta-framework-watcher-" + std::to_string(seed) +
                             "-" + std::to_string(i));
    if (std::filesystem::create_directory(candidate, ec)) {
      dir = std::move(candidate);
      break;
    }
    if (ec && ec != std::errc::file_exists) break;
  }
  CHECK(!dir.empty());
  if (dir.empty()) return zftest::finish();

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

  CHECK(watcher.start(dir.string(), [&](auto& events) {
    collector.handler()(events);
    throw std::runtime_error("callback");
  }, 5));
  write_file(dir / "throws.txt", "x");
  CHECK(collector.wait_for(FileChangeKind::Created, "throws.txt", std::chrono::seconds(5)));
  write_file(dir / "survived.txt", "x");
  CHECK(collector.wait_for(FileChangeKind::Created, "survived.txt", std::chrono::seconds(5)));
  watcher.stop();
  CHECK(watcher.errors().size() >= 2);

  HmrOptions options;
  options.root = dir.string();
  options.units = {{"a", "a.ts"}};
  options.auto_watch = true;
  options.debounce_ms = 10;
  std::atomic<bool> reject = false;
  std::promise<void> applied, reported;
  options.read_file = [&](const std::string& path) -> std::optional<std::string> {
    if (reject) throw std::runtime_error("read");
    std::ifstream input(dir / path);
    if (!input) return {};
    std::string value;
    std::getline(input, value);
    return value;
  };
  options.build = [](auto& unit, auto revision, auto& digest) {
    return BuildArtifact{unit.id, digest, revision};
  };
  options.evaluate = [](auto& artifact) { return std::make_shared<int>(artifact.version); };
  options.apply = [&](auto&, auto&, auto&) { applied.set_value(); };
  options.on_error = [&](auto) { reported.set_value(); };
  HmrController ctrl(options);
  write_file(dir / "a.ts", "v1");
  CHECK(applied.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  ctrl.ready();
  CHECK_EQ(ctrl.revision_of("a"), 1u);
  reject = true;
  ctrl.notify_file("a.ts");
  ctrl.notify_file("a.ts");
  CHECK(reported.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  ctrl.close();
  ctrl.ready();
  CHECK_EQ(ctrl.errors().size(), std::size_t{1});
  std::filesystem::remove_all(dir, ec);
  return zftest::finish();
}
