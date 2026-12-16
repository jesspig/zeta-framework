#pragma once

// Resource registry mechanism (IF-05): the five registry categories are mechanisms only; content and export
// policy stay with the application layer. Registration replaces an
// existing (category, name) entry and reports whether it was new.

#include <filesystem>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace zeta::framework {

inline constexpr std::string_view kResourceCategorySkills = "skills";
inline constexpr std::string_view kResourceCategoryPrompts = "prompts";
inline constexpr std::string_view kResourceCategoryThemes = "themes";

inline constexpr std::string_view kResourceCategoryAgents = "agents";
inline constexpr std::string_view kResourceCategorySchema = "schema";

bool is_known_resource_category(std::string_view category);
std::vector<std::string> known_resource_categories();

struct ResourceRegisterResult {
  bool ok = false;
  bool inserted_new = false;
  std::string code;
  std::string message;
};

class TrustGate {
 public:
  explicit TrustGate(std::vector<std::filesystem::path> initial = {});
  void authorize(const std::filesystem::path& root);
  void revoke(const std::filesystem::path& root);
  bool is_trusted(const std::filesystem::path& root) const;
  std::vector<std::string> trusted() const;

 private:
  mutable std::mutex mu_;
  std::vector<std::string> roots_;
};

struct ParsedResource {
  std::string name, description, body;
  std::map<std::string, std::string> frontmatter;
};

struct ResourceParseResult {
  bool ok = false;
  ParsedResource value;
  std::string code, resource_id, message;
};

struct ResourceEntry {
  std::string id, type, scope, content;
  std::filesystem::path root;
  std::string relative_path;
  bool embedded = false;
  std::optional<ResourceParseResult> parse;
};

struct ResourceManifest {
  std::vector<ResourceEntry> entries;
  std::size_t generation = 0;
};

struct ResourceLoadResult {
  bool ok;
  std::string code;
  ResourceEntry entry;
};

struct ResourceParser {
  std::string kind;
  std::function<ResourceParseResult(std::string_view, const ResourceEntry&)> parse;
};

using ResourceParsers = std::vector<ResourceParser>;
ResourceParseResult parse_resource(const ResourceEntry& entry, std::string_view content,
    const std::optional<ResourceParsers>& parsers = std::nullopt);

struct ResourceRegistryOptions {
  std::filesystem::path agent_root;
  std::optional<std::filesystem::path> project_root;
  std::shared_ptr<TrustGate> trust;
  std::vector<ResourceEntry> embedded;
  std::optional<ResourceParsers> parsers;
};

class ResourceRegistry {
 public:
  ResourceRegistry() = default;
  explicit ResourceRegistry(ResourceRegistryOptions options) : options_(std::move(options)) {}
  ResourceManifest discover();
  ResourceManifest refresh();
  ResourceLoadResult load(std::string_view id) const;

  ResourceRegisterResult register_resource(std::string category,
                                           std::string name,
                                           std::string content);
  bool unregister_resource(std::string_view category, std::string_view name);
  std::optional<std::string> find(std::string_view category,
                                  std::string_view name) const;
  std::vector<std::string> names(std::string_view category) const;
  std::size_t size() const;
  std::size_t size(std::string_view category) const;
  bool empty() const { return size() == 0; }

 private:
  friend class Reconciler;
  mutable std::mutex mu_;
  ResourceRegistryOptions options_;
  ResourceManifest manifest_;
  ResourceManifest scan_locked();
  std::map<std::pair<std::string, std::string>, std::string> entries_;
};

}  // namespace zeta::framework
