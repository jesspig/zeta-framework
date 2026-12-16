#include "zeta/framework/resources.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include "zeta/runtime/json.hpp"

namespace zeta::framework {

bool is_known_resource_category(std::string_view category) {
  return category == kResourceCategorySkills ||
         category == kResourceCategoryPrompts ||
         category == kResourceCategoryThemes ||
         category == kResourceCategoryAgents || category == kResourceCategorySchema;
}

std::vector<std::string> known_resource_categories() {
  return {std::string(kResourceCategorySkills),
          std::string(kResourceCategoryPrompts),
          std::string(kResourceCategoryThemes),
          std::string(kResourceCategoryAgents),
          std::string(kResourceCategorySchema)};
}

ResourceRegisterResult ResourceRegistry::register_resource(std::string category,
                                                           std::string name,
                                                           std::string content) {
  if (!is_known_resource_category(category)) {
    return ResourceRegisterResult{
        false, false, "E-REG-01",
        "unknown resource category: " + category +
            " (known: skills, prompts, themes, agents, schema)"};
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

namespace {
namespace fs = std::filesystem;

std::string normalized_root(const fs::path& root) {
  auto key = root.string();
  key.erase(key.find_last_not_of("/\\") + 1);
  for (auto& ch : key) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return key;
}

struct Layout {
  std::string_view type, directory, suffix;
  bool recursive;
};
constexpr Layout layouts[] = {
    {"skill", "skills", "SKILL.md", true}, {"prompt", "prompts", ".md", false},
    {"theme", "themes", ".json", false}, {"agents", "agents", "AGENTS.md", true},
    {"schema", "schema", ".json", false}};

void scan_root(ResourceManifest& manifest, const fs::path& root, const std::string& scope) {
  if (root.empty()) return;
  for (const auto& layout : layouts) {
    auto base = root / layout.directory;
    std::error_code ec;
    if (fs::is_symlink(base, ec)) continue;
    std::vector<std::string> paths;
    fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator{}; it.increment(ec)) {
      if (!layout.recursive) it.disable_recursion_pending();
      if (!fs::is_regular_file(it->symlink_status(ec))) continue;
      auto filename = it->path().filename().string();
      if (layout.recursive ? filename != layout.suffix : !filename.ends_with(layout.suffix)) continue;
      paths.push_back(it->path().lexically_relative(base).generic_string());
    }
    std::sort(paths.begin(), paths.end());
    for (const auto& path : paths) {
      std::string type(layout.type);
      manifest.entries.push_back({scope + ":" + type + ":" + path, type, scope, {},
                                  root, path, false, std::nullopt});
    }
  }
}

std::string trim(std::string_view value) {
  constexpr auto spaces = " \t\n\r\v\f";
  const auto first = value.find_first_not_of(spaces);
  if (first == value.npos) return {};
  return std::string(value.substr(first, value.find_last_not_of(spaces) - first + 1));
}
}  // namespace

TrustGate::TrustGate(std::vector<fs::path> initial) {
  for (const auto& root : initial) authorize(root);
}

void TrustGate::authorize(const fs::path& root) {
  std::lock_guard lock(mu_);
  auto key = normalized_root(root);
  if (std::find(roots_.begin(), roots_.end(), key) == roots_.end()) roots_.push_back(key);
}

void TrustGate::revoke(const fs::path& root) {
  std::lock_guard lock(mu_);
  std::erase(roots_, normalized_root(root));
}

bool TrustGate::is_trusted(const fs::path& root) const {
  std::lock_guard lock(mu_);
  return std::find(roots_.begin(), roots_.end(), normalized_root(root)) != roots_.end();
}

std::vector<std::string> TrustGate::trusted() const {
  std::lock_guard lock(mu_);
  return roots_;
}

ResourceManifest ResourceRegistry::scan_locked() {
  ResourceManifest next{options_.embedded, manifest_.generation + 1};
  for (auto& item : next.entries) item.embedded = true;
  scan_root(next, options_.agent_root, "agent");
  if (options_.project_root) scan_root(next, *options_.project_root, "project");
  manifest_ = std::move(next);
  return manifest_;
}

ResourceManifest ResourceRegistry::discover() {
  std::lock_guard lock(mu_);
  return manifest_.generation ? manifest_ : scan_locked();
}

ResourceManifest ResourceRegistry::refresh() {
  std::lock_guard lock(mu_);
  return scan_locked();
}

ResourceLoadResult ResourceRegistry::load(std::string_view id) const {
  ResourceEntry entry;
  {
    std::lock_guard lock(mu_);
    const auto& list = manifest_.entries;
    auto it = std::find_if(list.begin(), list.end(), [&](const auto& item) { return item.id == id; });
    if (it == list.end()) return {false, "RESOURCE_NOT_FOUND", {}};
    entry = *it;
  }
  if (entry.scope == "project" && (!options_.trust || !options_.trust->is_trusted(entry.root)))
    return {false, "TRUST_REQUIRED", {}};
  if (!entry.embedded) {
    for (const auto& layout : layouts) {
      if (layout.type != entry.type) continue;
      auto path = entry.root;
      for (const auto& part : fs::path(layout.directory) / entry.relative_path) {
        path /= part;
        std::error_code ec;
        if (fs::is_symlink(path, ec)) return {false, "RESOURCE_NOT_FOUND", {}};
      }
      std::ifstream input(path, std::ios::binary);
      if (input) entry.content.assign(std::istreambuf_iterator<char>(input), {});
    }
  }
  entry.parse = parse_resource(entry, entry.content, options_.parsers);
  return {true, {}, std::move(entry)};
}

ResourceParseResult parse_resource(const ResourceEntry& entry, std::string_view content,
                                   const std::optional<ResourceParsers>& parsers) {
  auto fail = [&](std::string message, std::string code = "INVALID_CONTENT") {
    return ResourceParseResult{false, {}, code, entry.id, message};
  };
  const auto& kind = entry.type;
  if (parsers) {
    for (const auto& parser : *parsers) {
      if (parser.kind != kind) continue;
      try {
        return parser.parse(content, entry);
      } catch (const std::exception& error) {
        return fail(error.what());
      } catch (...) {
        return fail("parser failed");
      }
    }
    return fail("no parser for " + kind, "FORMAT_MISMATCH");
  }
  ParsedResource result;
  auto& fields = result.frontmatter;
  auto field = [&](const std::string& key, const std::string& fallback = "") {
    auto it = fields.find(key);
    return it == fields.end() ? fallback : it->second;
  };
  if (kind == "theme" || kind == "schema") {
    auto json = runtime::parse_json(content);
    if (!json.ok()) return fail(kind + ": invalid JSON");
    if (!json.value->is_object()) return fail(kind + ": expected an object");
    for (const auto& [key, item] : *json.value->as_object())
      if (auto str = item.as_string()) fields[key] = *str;
    if (kind == "schema") {
      result.name = field("title");
      if (result.name.empty()) result.name = field("id");
      if (result.name.empty()) result.name = entry.relative_path;
    } else {
      result.name = field("name");
    }
  } else if (kind == "prompt" || kind == "skill" || kind == "agents") {
    if (content.starts_with("---")) {
      auto start = content.starts_with("---\r\n") ? 5u : content.starts_with("---\n") ? 4u : 0u;
      auto stop = content.find("\n---", start);
      if (!start || stop == content.npos) return fail("unterminated frontmatter", "FORMAT_MISMATCH");
      auto header = content.substr(start, stop - start);
      content.remove_prefix(stop + 4);
      if (content.starts_with("\r")) content.remove_prefix(1);
      if (content.starts_with("\n")) content.remove_prefix(1);
      while (!header.empty()) {
        auto n = header.find('\n');
        auto line = header.substr(0, n);
        header.remove_prefix(n == header.npos ? header.size() : n + 1);
        if (trim(line).empty()) continue;
        auto sep = line.find(':');
        if (sep == 0 || sep == line.npos) return fail("invalid frontmatter line: " + std::string(line), "FORMAT_MISMATCH");
        auto value = trim(line.substr(sep + 1));
        if (value.starts_with('\'') || value.starts_with('"')) value.erase(0, 1);
        if (value.ends_with('\'') || value.ends_with('"')) value.pop_back();
        fields[trim(line.substr(0, sep))] = value;
      }
    }
    result.name = field("name", kind == "prompt" ? entry.relative_path : "");
  } else {
    return fail("no parser for " + kind, "FORMAT_MISMATCH");
  }
  if (kind != "prompt" && kind != "schema" && result.name.empty()) return fail(kind + ": missing name");
  result.description = field("description");
  result.body = content;
  return {true, std::move(result), {}, {}, {}};
}

}  // namespace zeta::framework
