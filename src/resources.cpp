#include "zeta/framework/resources.hpp"

namespace zeta::framework {

bool is_known_resource_category(std::string_view category) {
  return category == kResourceCategorySkills ||
         category == kResourceCategoryPrompts ||
         category == kResourceCategoryThemes;
}

std::vector<std::string> known_resource_categories() {
  return {std::string(kResourceCategorySkills),
          std::string(kResourceCategoryPrompts),
          std::string(kResourceCategoryThemes)};
}

ResourceRegisterResult ResourceRegistry::register_resource(std::string category,
                                                           std::string name,
                                                           std::string content) {
  if (!is_known_resource_category(category)) {
    return ResourceRegisterResult{
        false, false, "E-REG-01",
        "unknown resource category: " + category +
            " (known: skills, prompts, themes)"};
  }
  if (name.empty()) {
    return ResourceRegisterResult{false, false, "E-REG-01",
                                  "resource name must be non-empty"};
  }
  const std::lock_guard<std::mutex> lock(mu_);
  const auto key = std::make_pair(category, name);
  const bool inserted_new = entries_.find(key) == entries_.end();
  entries_[key] = std::move(content);
  return ResourceRegisterResult{true, inserted_new, "", ""};
}

bool ResourceRegistry::unregister_resource(std::string_view category,
                                           std::string_view name) {
  const std::lock_guard<std::mutex> lock(mu_);
  return entries_.erase(std::make_pair(std::string(category),
                                       std::string(name))) > 0;
}

std::optional<std::string> ResourceRegistry::find(std::string_view category,
                                                  std::string_view name) const {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = entries_.find(std::make_pair(std::string(category),
                                         std::string(name)));
  if (it == entries_.end()) return std::nullopt;
  return it->second;
}

std::vector<std::string> ResourceRegistry::names(std::string_view category) const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::string> out;
  for (const auto& kv : entries_) {
    if (kv.first.first == category) out.push_back(kv.first.second);
  }
  return out;
}

std::size_t ResourceRegistry::size() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return entries_.size();
}

std::size_t ResourceRegistry::size(std::string_view category) const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::size_t count = 0;
  for (const auto& kv : entries_) {
    if (kv.first.first == category) ++count;
  }
  return count;
}

}  // namespace zeta::framework
