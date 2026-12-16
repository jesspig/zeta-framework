#include "test_framework.hpp"
#include "test_util.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>

#include "zeta/framework/loader.hpp"

using namespace zeta::framework;
namespace fs = std::filesystem;

namespace {

ExtensionLoader make_loader() {
  const std::vector<std::string> tags = {"windows", "x64"};
  ExtensionReviewConfig config;
  config.trusted = true;
  return ExtensionLoader(tags, {}, {}, {}, config);
}

}  // namespace

int main() {
  // Directory scan registers the five-state records without loading.
  const auto scan_dir = zftest_util::fresh_dir("zeta-framework-loader-scan");
  zftest_util::write_manifest_file(scan_dir / "good.json", "ext.good",
                                   "missing.dll", "");
  zftest_util::write_manifest_file(scan_dir / "excluded.json", "ext.excluded",
                                   "missing.dll", "", "ext.excluded");
  {
    std::ofstream out(scan_dir / "broken.json", std::ios::trunc);
    out << "{oops";
  }
  {
    ExtensionLoader loader = make_loader();
    auto created = loader.scan_directory(scan_dir.string());
    CHECK_EQ(created.size(), std::size_t{3});
    CHECK_EQ(loader.records().size(), std::size_t{3});
    CHECK_EQ(loader.records_in_state(LoadState::Discovered).size(), std::size_t{1});
    CHECK_EQ(loader.records_in_state(LoadState::Skipped).size(), std::size_t{1});
    CHECK_EQ(loader.records_in_state(LoadState::Failed).size(), std::size_t{1});
    if (auto rec = loader.record("ext.good")) {
      CHECK(rec->state == LoadState::Discovered);
    } else {
      CHECK(false);
    }
    if (auto rec = loader.record("ext.excluded")) {
      CHECK(rec->state == LoadState::Skipped);
    } else {
      CHECK(false);
    }
    if (auto rec = loader.record("broken")) {
      CHECK(rec->state == LoadState::Failed);
      CHECK_EQ(rec->error_code, std::string("E-LOAD-01"));
    } else {
      CHECK(false);
    }

    // Missing library file fails the load with E-LOAD-01.
    auto missing = loader.load_in_process("ext.good");
    CHECK(!missing.ok);
    CHECK_EQ(missing.error_code, std::string("E-LOAD-01"));
    if (auto rec = loader.record("ext.good")) {
      CHECK(rec->state == LoadState::Failed);
    }

    // Skipped records cannot be loaded and stay skipped.
    auto skipped = loader.load_in_process("ext.excluded");
    CHECK(!skipped.ok);
    if (skipped.record) CHECK(skipped.record->state == LoadState::Skipped);
    if (auto rec = loader.record("ext.excluded")) {
      CHECK(rec->state == LoadState::Skipped);
    }

    // Unknown ids and unload of non-loaded extensions fail cleanly.
    CHECK(!loader.load_in_process("ext.unknown").ok);
    CHECK(!loader.unload("ext.good", 10).ok);
    CHECK(!loader.begin_call("ext.good").valid());
    // Duplicate registration fails deterministically and leaves the
    // original record untouched.
    {
      Manifest dup;
      dup.id = "ext.good";
      auto dup_outcome =
          loader.register_manifest_outcome(dup, scan_dir.string());
      CHECK(!dup_outcome.ok);
      CHECK_EQ(dup_outcome.error_code, std::string("E-LOAD-01"));
      CHECK(dup_outcome.message.find("duplicate") != std::string::npos);
      if (auto rec = loader.record("ext.good")) {
        CHECK(rec->state == LoadState::Failed);
      }
    }
  }

  // Quiet-confirmed unload: an outstanding call token refuses the
  // dlclose until released; unload then fully removes contributions.
  {
    ExtensionLoader loader = make_loader();
    const auto dir = zftest_util::fresh_dir("zeta-framework-loader-quiet");
    const std::string file_name = zftest_util::copy_plugin(SAMPLE_PLUGIN_PATH, dir);
    const std::string digest = zftest_util::sha256_of_file(dir / file_name);
    zftest_util::write_manifest(dir, "ext.sample", file_name, digest);
    loader.register_manifest_file((dir / "manifest.json").string());
    auto loaded = loader.load_in_process("ext.sample");
    CHECK(loaded.ok);
    CHECK(loader.raise_init_level(InitLevel::Ready));
    {
      auto duplicate_load = loader.load_in_process("ext.sample");
      CHECK(!duplicate_load.ok);
      CHECK(duplicate_load.message.find("PLUGIN_ALREADY_INSTALLED") !=
            std::string::npos);
    }
    CHECK_EQ(loader.contributions().by_owner("ext.sample").size(), std::size_t{6});

    {
      auto token = loader.begin_call("ext.sample");
      CHECK(token.valid());
      auto refused = loader.unload("ext.sample", 60);
      CHECK(!refused.ok);
      CHECK(refused.message.find("outstanding") != std::string::npos);
      if (auto rec = loader.record("ext.sample")) {
        CHECK(rec->state == LoadState::Active);
      }
      CHECK_EQ(loader.contributions().by_owner("ext.sample").size(), std::size_t{6});
    }
    auto unloaded = loader.unload("ext.sample", 1000);
    CHECK(unloaded.ok);
    if (auto rec = loader.record("ext.sample")) {
      CHECK(rec->state == LoadState::Discovered);
      CHECK(!rec->initialized);
    }
    CHECK(loader.contributions().by_owner("ext.sample").empty());

    // The same extension loads cleanly again after unload.
    auto reloaded = loader.load_in_process("ext.sample");
    CHECK(reloaded.ok);
    if (auto rec = loader.record("ext.sample")) {
      CHECK(rec->initialized);
    }
    CHECK_EQ(loader.contributions().by_owner("ext.sample").size(), std::size_t{6});
    CHECK(loader.unload("ext.sample", 1000).ok);
  }

  // Unload race regression: begin_call during a pending unload
  // cannot sneak a new outstanding call past the zero check.
  {
    ExtensionLoader loader = make_loader();
    const auto dir = zftest_util::fresh_dir("zeta-framework-loader-race");
    const std::string file_name =
        zftest_util::copy_plugin(SAMPLE_PLUGIN_PATH, dir);
    const std::string digest = zftest_util::sha256_of_file(dir / file_name);
    zftest_util::write_manifest(dir, "ext.sample", file_name, digest);
    loader.register_manifest_file((dir / "manifest.json").string());
    CHECK(loader.load_in_process("ext.sample").ok);
    CHECK(loader.raise_init_level(InitLevel::Ready));
    auto holder = loader.begin_call("ext.sample");
    CHECK(holder.valid());
    std::atomic<bool> unload_done{false};
    std::atomic<bool> unload_ok{false};
    std::thread unloader([&] {
      auto result = loader.unload("ext.sample", 5000);
      unload_ok.store(result.ok);
      unload_done.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    std::atomic<bool> probe_done{false};
    std::atomic<bool> probe_valid{true};
    std::thread probe([&] {
      auto token = loader.begin_call("ext.sample");
      probe_valid.store(token.valid());
      probe_done.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(!probe_done.load());
    holder = CallToken{};
    unloader.join();
    probe.join();
    CHECK(unload_done.load());
    CHECK(unload_ok.load());
    CHECK(!probe_valid.load());
    if (auto rec = loader.record("ext.sample")) {
      CHECK(rec->state == LoadState::Discovered);
    } else {
      CHECK(false);
    }
  }
  return zftest::finish();
}