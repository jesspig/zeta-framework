#pragma once

// Resource registry mechanism (IF-05): the three registry categories
// skills / prompts / themes are mechanisms only; content and export
// policy stay with the application layer. Registration replaces an
// existing (category, name) entry and reports whether it was new.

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

bool is_known_resource_category(std::string_view category);
std::vector<std::string> known_resource_categories();

struct ResourceRegisterResult {
  bool ok = false;
  bool inserted_new = false;
  std::string code;
  std::string message;
};

class ResourceRegistry {
 public:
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
  std::map<std::pair<std::string, std::string>, std::string> entries_;
};

}  // namespace zeta::framework
