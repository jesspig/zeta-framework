#include "test_framework.hpp"

#include "zeta/framework/resources.hpp"

using namespace zeta::framework;

int main() {
  CHECK(is_known_resource_category("skills"));
  CHECK(is_known_resource_category(kResourceCategoryPrompts));
  CHECK(is_known_resource_category("themes"));
  CHECK(!is_known_resource_category("widgets"));
  CHECK(!is_known_resource_category(""));
  CHECK_EQ(known_resource_categories().size(), std::size_t{3});

  ResourceRegistry registry;
  CHECK(registry.empty());

  auto first = registry.register_resource("skills", "code-review", "body-1");
  CHECK(first.ok);
  CHECK(first.inserted_new);
  auto theme = registry.register_resource("themes", "dark", "colors");
  CHECK(theme.ok);
  CHECK(theme.inserted_new);
  CHECK_EQ(registry.size(), std::size_t{2});
  CHECK_EQ(registry.size("skills"), std::size_t{1});
  CHECK_EQ(registry.size("prompts"), std::size_t{0});
  CHECK_EQ(registry.size("themes"), std::size_t{1});

  // Duplicate registration replaces content and reports not-new.
  auto replaced = registry.register_resource("skills", "code-review", "body-2");
  CHECK(replaced.ok);
  CHECK(!replaced.inserted_new);
  CHECK_EQ(registry.size(), std::size_t{2});
  auto found = registry.find("skills", "code-review");
  CHECK(found.has_value());
  if (found) CHECK_EQ(*found, std::string("body-2"));

  const std::vector<std::string> expect_skills = {"code-review"};
  CHECK(registry.names("skills") == expect_skills);
  CHECK(registry.names("prompts").empty());
  CHECK(!registry.find("skills", "missing").has_value());

  // Unknown categories and empty names reject with E-REG-01.
  auto bad_category = registry.register_resource("widgets", "x", "y");
  CHECK(!bad_category.ok);
  CHECK_EQ(bad_category.code, std::string("E-REG-01"));
  CHECK(!registry.register_resource("skills", "", "y").ok);
  CHECK_EQ(registry.size(), std::size_t{2});

  CHECK(registry.unregister_resource("themes", "dark"));
  CHECK(!registry.unregister_resource("themes", "dark"));
  CHECK_EQ(registry.size(), std::size_t{1});
  CHECK(registry.unregister_resource("skills", "code-review"));
  CHECK(registry.empty());

  return zftest::finish();
}
