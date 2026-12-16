#include <filesystem>
#include <fstream>
#include <iostream>

#include "zeta/framework/framework.hpp"

namespace fs = std::filesystem;

int main() {
  using namespace zeta::framework;
  const std::vector<std::string> tags = {"windows", "x64"};
  FrameworkHost host(tags);
  ComponentRegistry components;
  auto component = std::make_shared<int>(1);
  if (!components.add(component) || components.size() != 1) return 1;
  auto pair = objects::memory_link_pair({.generation = 7});
  if (pair.second.generation() != 7) return 1;
  pair.first.close();
  static_assert(sizeof(objects::Admission) > 0);
  static_assert(sizeof(objects::JobRunner) > 0);
  static_assert(sizeof(objects::Rollout) > 0);

  // Install layout: the plugin library sits next to its manifest.
  const auto dir = fs::temp_directory_path() / "zeta-framework-downstream-smoke";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const std::string file_name =
      fs::path(DOWNSTREAM_PLUGIN_PATH).filename().string();
  fs::copy_file(DOWNSTREAM_PLUGIN_PATH, dir / file_name,
                fs::copy_options::overwrite_existing, ec);
  if (ec) {
    std::cerr << "downstream plugin copy failed\n";
    return 1;
  }

  std::ifstream bytes_in(dir / file_name, std::ios::binary);
  const std::string plugin_bytes(
      (std::istreambuf_iterator<char>(bytes_in)),
      std::istreambuf_iterator<char>());
  Manifest manifest;
  manifest.id = "ext.downstream";
  manifest.libraries.push_back(LibraryVariant{
      {"windows", "x64"}, file_name,
      "sha256:" + zeta::framework::sha256_hex(plugin_bytes)});
  ExtensionReviewConfig trusted;
  trusted.trusted = true;
  host.loader().set_review_policy(trusted);
  host.loader().register_manifest(manifest, dir.generic_string());
  auto outcome = host.loader().load_in_process("ext.downstream");
  if (!outcome.ok) {
    std::cerr << "downstream load failed: " << outcome.error_code << " "
              << outcome.message << "\n";
    return 1;
  }
  const auto found = host.contributions().find(
      ContributionKind::Service, "downstream.echo");
  if (!found.has_value()) {
    std::cerr << "downstream contribution missing\n";
    return 1;
  }
  std::cout << "downstream smoke ok: ext.downstream loaded via "
               "find_package + zeta_add_extension, contribution "
            << found->name << " owner=" << found->owner_id << "\n";
  return host.loader().unload("ext.downstream", 1000).ok ? 0 : 1;
}