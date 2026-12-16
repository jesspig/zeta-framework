#pragma once
// Shared helpers for loader tests: temp dirs, plugin copies, manifests.

#include <filesystem>
#include <fstream>
#include <string>

#include "sha256.hpp"
#include "zeta/framework/objects.hpp"
#include "zeta/runtime/json.hpp"

namespace zftest_util {

inline std::filesystem::path fresh_dir(const std::string& name) {
  auto dir = std::filesystem::temp_directory_path() / name;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  return dir;
}

inline std::string sha256_of_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());
  return zeta::framework::detail::sha256_hex(bytes);
}

// Copies a built plugin library next to the test manifest. Returns
// the plain file name to put into the manifest libraries entry.
inline std::string copy_plugin(const std::string& source_path,
                               const std::filesystem::path& dir) {
  const std::filesystem::path src(source_path);
  const std::string file_name = src.filename().string();
  std::error_code ec;
  std::filesystem::copy_file(src, dir / file_name,
                             std::filesystem::copy_options::overwrite_existing,
                             ec);
  return file_name;
}

inline void write_manifest_file(const std::filesystem::path& file_path,
                                const std::string& id,
                                const std::string& library,
                                const std::string& sha256_hex,
                                const std::string& exclude_pattern = "") {
  using zeta::framework::Value;
  Value::Array tags = {Value::string("windows"), Value::string("x64")};
  Value::Object variant;
  variant.emplace_back("tags", Value::array(std::move(tags)));
  variant.emplace_back("library", Value::string(library));
  if (!sha256_hex.empty()) {
    const std::string digest =
        sha256_hex.rfind("sha256:", 0) == 0 ? sha256_hex : "sha256:" + sha256_hex;
    variant.emplace_back("sha256", Value::string(digest));
  }
  Value::Object identity;
  identity.emplace_back("id", Value::string(id));
  Value::Object members;
  members.emplace_back("manifest_version", Value::i64(1));
  members.emplace_back("identity", Value::object(std::move(identity)));
  members.emplace_back(
      "libraries", Value::array({Value::object(std::move(variant))}));
  if (!exclude_pattern.empty()) {
    members.emplace_back(
        "exclude", Value::array({Value::string(exclude_pattern)}));
  }
  auto text =
      zeta::runtime::serialize_json(Value::object(std::move(members)));
  std::ofstream out(file_path, std::ios::trunc);
  if (text.ok()) out << *text.text;
}

inline void write_manifest(const std::filesystem::path& dir,
                           const std::string& id, const std::string& library,
                           const std::string& sha256_hex,
                           const std::string& exclude_pattern = "") {
  write_manifest_file(dir / "manifest.json", id, library, sha256_hex,
                      exclude_pattern);
}

}  // namespace zftest_util
