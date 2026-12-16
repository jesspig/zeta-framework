#include "test_framework.hpp"

#include "test_util.hpp"
#include "zeta/framework/resources.hpp"

using namespace zeta::framework;

int main() {
  CHECK(is_known_resource_category("skills"));
  CHECK(is_known_resource_category(kResourceCategoryPrompts));
  CHECK(is_known_resource_category("themes"));
  CHECK(!is_known_resource_category("widgets"));
  CHECK(!is_known_resource_category(""));
  CHECK_EQ(known_resource_categories().size(), std::size_t{5});

  CHECK(is_known_resource_category("agents"));
  CHECK(is_known_resource_category("schema"));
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

  const auto root = zftest_util::fresh_dir("zf-resource-discovery");
  const auto project = root / "Project";
  auto seed = [](const auto& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
  };
  seed(root / "skills/demo/SKILL.md", "---\r\nname: 'demo'\r\n---\r\nbody");
  seed(root / "agents/team/AGENTS.md", "---\nname: helper\n---\nnotes");
  seed(root / "themes/t.json", R"({"name":"light","n":2})");
  seed(root / "schema/a.json", R"({"id":"abc"})");
  seed(root / "prompts/ignored/x.md", "nested");
  seed(project / "prompts/test.md", "private");
  auto gate = std::make_shared<TrustGate>();
  ResourceRegistryOptions opts{root, project, gate};
  opts.embedded.push_back({"builtin", "prompt", "agent", "hello", {}, "intro.md"});
  ResourceRegistry disk(opts);
  CHECK_EQ(disk.load("builtin").code, "RESOURCE_NOT_FOUND");
  const auto first_scan = disk.discover();
  CHECK_EQ(first_scan.generation, 1u);
  CHECK_EQ(first_scan.entries.size(), 6u);
  for (const auto& entry : first_scan.entries) {
    CHECK(!entry.parse);
    if (!entry.embedded) CHECK(entry.content.empty());
  }
  auto parsed = [&](const std::string& id) {
    auto loaded = disk.load(id);
    CHECK(loaded.ok && loaded.entry.parse && loaded.entry.parse->ok);
    return loaded.entry.parse.value_or(ResourceParseResult{}).value;
  };
  CHECK_EQ(parsed("builtin").body, "hello");
  CHECK_EQ(parsed("agent:skill:demo/SKILL.md").name, "demo");
  CHECK_EQ(parsed("agent:agents:team/AGENTS.md").body, "notes");
  CHECK_EQ(parsed("agent:theme:t.json").frontmatter.size(), 1u);
  CHECK_EQ(parsed("agent:schema:a.json").name, "abc");
  const std::string id = "project:prompt:test.md";
  CHECK_EQ(disk.load(id).code, "TRUST_REQUIRED");
  gate->authorize((root / "PROJECT").string() + "/");
  CHECK_EQ(parsed(id).name, "test.md");
  CHECK_EQ(parsed(id).body, "private");
  gate->revoke(project);
  CHECK_EQ(disk.load(id).code, "TRUST_REQUIRED");
  seed(root / "schema/new.json", "[");
  CHECK_EQ(disk.discover().entries.size(), 6u);
  CHECK_EQ(disk.refresh().generation, 2u);
  CHECK_EQ(disk.discover().entries.size(), 7u);
  auto invalid = disk.load("agent:schema:new.json");
  CHECK(invalid.entry.parse && invalid.entry.parse->code == "INVALID_CONTENT");
  std::filesystem::remove_all(root);

  ResourceEntry skill{"broken", "skill", "agent", {}, {}, "SKILL.md"};
  for (auto text : {"---", "---\nno colon\n---", "---\n:x\n---"}) {
    auto bad = parse_resource(skill, text);
    CHECK(!bad.ok && bad.code == "FORMAT_MISMATCH" && bad.resource_id == skill.id);
  }
  CHECK_EQ(parse_resource(skill, "plain").code, "INVALID_CONTENT");
  CHECK_EQ(parse_resource(skill, "plain", ResourceParsers{}).code, "FORMAT_MISMATCH");
  ResourceParsers custom{{"skill", [](std::string_view s, const ResourceEntry&) {
    return ResourceParseResult{true, {"custom", {}, std::string(s), {}}};
  }}};
  CHECK_EQ(parse_resource(skill, "plain", custom).value.name, "custom");

  return zftest::finish();
}
