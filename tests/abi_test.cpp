#include "test_framework.hpp"
#include "test_util.hpp"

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

// Copies the plugin into a fresh manifest dir with a correct digest,
// registers and loads it. Returns the loader-owned record on success.
LoadOutcome load_plugin(ExtensionLoader& loader, const std::string& id,
                        const std::string& plugin_path,
                        const std::string& dir_name) {
  const auto dir = zftest_util::fresh_dir(dir_name);
  const std::string file_name = zftest_util::copy_plugin(plugin_path, dir);
  const std::string digest = zftest_util::sha256_of_file(dir / file_name);
  zftest_util::write_manifest(dir, id, file_name, digest);
  loader.register_manifest_file((dir / "manifest.json").string());
  return loader.load_in_process(id);
}

}  // namespace

int main() {
  // Raw plugin: deprecated alias resolution + producer-allocated
  // payload copied synchronously by the host callback.
  {
    ExtensionLoader loader = make_loader();
    std::string logged;
    loader.set_log_handler([&](int level, const std::string& category,
                               const std::string& message) {
      (void)level;
      logged = category + ":" + message;
    });
    auto outcome = load_plugin(loader, "ext.raw", RAW_PLUGIN_PATH,
                               "zeta-framework-abi-raw");
    CHECK(outcome.ok);
    CHECK(outcome.record.has_value());
    if (outcome.record) {
      CHECK(outcome.record->state == LoadState::Active);
      CHECK(outcome.record->initialized);
      CHECK(!outcome.record->needs_restart);
      CHECK_EQ(outcome.record->plugin_abi_version, 1u);
      CHECK(outcome.record->abi_via_alias);
    }
    auto found = loader.contributions().find(ContributionKind::Service, "raw.echo");
    CHECK(found.has_value());
    if (found) {
      CHECK_EQ(found->owner_id, std::string("ext.raw"));
      const Value* iface = found->payload.find("interface");
      CHECK(iface != nullptr);
      if (iface != nullptr) CHECK_EQ(*iface->as_string(), std::string("raw.echo"));
    }
    CHECK_EQ(logged, std::string("ext.raw:raw init"));
    CHECK(loader.unload("ext.raw", 1000).ok);
    CHECK(loader.contributions().by_owner("ext.raw").empty());
  }

  // Low ABI plugin: not in the host accepted set, rejected with
  // VERSION_MISMATCH before init (no permanent needs-restart hold).
  {
    ExtensionLoader loader = make_loader();
    auto outcome = load_plugin(loader, "ext.lowabi", LOW_PLUGIN_PATH,
                               "zeta-framework-abi-low");
    CHECK(!outcome.ok);
    CHECK_EQ(outcome.error_code, std::string("E-ABI-01"));
    CHECK(outcome.message.find("VERSION_MISMATCH") != std::string::npos);
    if (outcome.record) {
      CHECK(outcome.record->state == LoadState::Failed);
      CHECK(!outcome.record->needs_restart);
      CHECK(!outcome.record->initialized);
      CHECK_EQ(outcome.record->plugin_abi_version, 0u);
      CHECK(!outcome.record->abi_via_alias);
    }
    CHECK(loader.contributions().by_owner("ext.lowabi").empty());
    CHECK(!loader.unload("ext.lowabi", 1000).ok);
  }

  // Future ABI plugin: rejected before init with E-ABI-01.
  {
    ExtensionLoader loader = make_loader();
    auto outcome = load_plugin(loader, "ext.future", FUTURE_PLUGIN_PATH,
                               "zeta-framework-abi-future");
    CHECK(!outcome.ok);
    CHECK_EQ(outcome.error_code, std::string("E-ABI-01"));
    if (outcome.record) CHECK(outcome.record->state == LoadState::Failed);
    CHECK(loader.contributions().by_owner("ext.future").empty());
  }

  // SDK sample plugin: digest gate passes, init level gates init.
  {
    ExtensionLoader loader = make_loader();
    auto outcome = load_plugin(loader, "ext.sample", SAMPLE_PLUGIN_PATH,
                               "zeta-framework-abi-sample");
    CHECK(outcome.ok);
    if (outcome.record) {
      CHECK(outcome.record->state == LoadState::Loaded);
      CHECK(outcome.record->needs_restart);
      CHECK(!outcome.record->initialized);
    }
    CHECK(loader.contributions().by_owner("ext.sample").empty());
    // Raising below the required level (Ready=2) changes nothing.
    CHECK(!loader.raise_init_level(InitLevel::Core));
    if (auto rec = loader.record("ext.sample")) {
      CHECK(rec->needs_restart);
      CHECK(!rec->initialized);
    }
    // Reaching the required level initializes and registers all six.
    CHECK(loader.raise_init_level(InitLevel::Ready));
    if (auto rec = loader.record("ext.sample")) {
      CHECK(rec->initialized);
      CHECK(!rec->needs_restart);
    }
    const auto owned = loader.contributions().by_owner("ext.sample");
    CHECK_EQ(owned.size(), std::size_t{6});
    CHECK(loader.contributions().find(ContributionKind::Coeffect, "sample.enabled").has_value());
    CHECK(loader.contributions().find(ContributionKind::Fiber, "sample-fiber").has_value());
    CHECK(loader.contributions().find(ContributionKind::Service, "sample.echo").has_value());
    CHECK(loader.contributions().find(ContributionKind::Resource, "sample-skill").has_value());
    CHECK(loader.contributions().find(ContributionKind::Command, "sample.ping").has_value());
    CHECK(loader.contributions().find(ContributionKind::Observer, "sample-observer").has_value());
    CHECK(loader.unload("ext.sample", 1000).ok);
    CHECK(loader.contributions().by_owner("ext.sample").empty());
  }

  // Digest mismatch: rejected E-LOAD-02 before any library load.
  {
    ExtensionLoader loader = make_loader();
    const auto dir = zftest_util::fresh_dir("zeta-framework-abi-digest");
    const std::string file_name = zftest_util::copy_plugin(SAMPLE_PLUGIN_PATH, dir);
    const std::string zeros(64, '0');
    zftest_util::write_manifest(dir, "ext.sample", file_name, zeros);
    loader.register_manifest_file((dir / "manifest.json").string());
    auto outcome = loader.load_in_process("ext.sample");
    CHECK(!outcome.ok);
    CHECK_EQ(outcome.error_code, std::string("E-LOAD-02"));
    if (outcome.record) CHECK(outcome.record->state == LoadState::Failed);
    CHECK(loader.contributions().by_owner("ext.sample").empty());
  }

  // Library outside the manifest directory: rejected unless the host
  // explicitly allows the directory.
  {
    const auto dir = zftest_util::fresh_dir("zeta-framework-abi-outside");
    zftest_util::write_manifest(dir, "ext.sample", SAMPLE_PLUGIN_PATH,
                              zftest_util::sha256_of_file(SAMPLE_PLUGIN_PATH));
    ExtensionLoader loader = make_loader();
    loader.register_manifest_file((dir / "manifest.json").string());
    auto outcome = loader.load_in_process("ext.sample");
    CHECK(!outcome.ok);
    CHECK_EQ(outcome.error_code, std::string("E-LOAD-02"));

    const std::vector<std::string> tags = {"windows", "x64"};
    const std::string plugin_dir =
        fs::path(SAMPLE_PLUGIN_PATH).parent_path().generic_string();
    ExtensionReviewConfig trusted;
    trusted.trusted = true;
    ExtensionLoader allowing(tags, {}, {}, {plugin_dir}, trusted);
    allowing.register_manifest_file((dir / "manifest.json").string());
    auto allowed_outcome = allowing.load_in_process("ext.sample");
    CHECK(allowed_outcome.ok);
    CHECK(allowing.unload("ext.sample", 1000).ok);
  }

  return zftest::finish();
}