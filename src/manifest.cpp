#include "zeta/framework/manifest.hpp"

#include <algorithm>
#include <unordered_set>

#include "zeta/framework/extension_policy.hpp"
#include "zeta/runtime/json.hpp"

namespace zeta::framework {
namespace {

bool is_valid_digest_value(const std::string& text) {
  return parse_digest_hex(text).has_value();
}

std::vector<std::string> parse_string_array(const Value* value,
                                            const char* partition,
                                            std::vector<ManifestDiagnostic>& diagnostics) {
  std::vector<std::string> out;
  if (value == nullptr) return out;
  if (!value->is_array()) {
    diagnostics.push_back(ManifestDiagnostic{
        partition, "E-LOAD-01",
        std::string("partition ") + partition + " must be an array"});
    return out;
  }
  std::size_t index = 0;
  for (const auto& item : *value->as_array()) {
    if (!item.is_string() || item.as_string()->empty()) {
      diagnostics.push_back(ManifestDiagnostic{
          partition, "E-LOAD-01",
          std::string("dropping invalid entry in ") + partition +
              " at index " + std::to_string(index)});
    } else {
      out.push_back(*item.as_string());
    }
    ++index;
  }
  return out;
}

bool host_has_all(const std::vector<std::string>& host_tags,
                  const std::vector<std::string>& variant_tags) {
  const std::unordered_set<std::string> host(host_tags.begin(), host_tags.end());
  for (const auto& tag : variant_tags) {
    if (host.count(tag) == 0) return false;
  }
  return true;
}

bool matches_any(const std::vector<std::string>& patterns, const std::string& id) {
  for (const auto& pattern : patterns) {
    if (glob_match(pattern, id)) return true;
  }
  return false;
}

}  // namespace

const char* load_state_name(LoadState state) {
  switch (state) {
    case LoadState::Discovered: return "discovered";
    case LoadState::Loaded: return "loaded";
    case LoadState::Active: return "active";
    case LoadState::Skipped: return "skipped";
    case LoadState::Failed: return "failed";
  }
  return "unknown";
}

bool glob_match(std::string_view pattern, std::string_view value) {
  // Iterative wildcard match with backtracking on '*'.
  std::size_t p = 0;
  std::size_t v = 0;
  std::size_t star_p = std::string_view::npos;
  std::size_t star_v = 0;
  while (v < value.size()) {
    if (p < pattern.size() &&
        (pattern[p] == '?' || pattern[p] == value[v])) {
      ++p;
      ++v;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star_p = p;
      star_v = v;
      ++p;
    } else if (star_p != std::string_view::npos) {
      p = star_p + 1;
      ++star_v;
      v = star_v;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

ManifestParseResult parse_manifest_value(const Value& value) {
  ManifestParseResult result;
  if (!value.is_object()) {
    result.error = "manifest must be a JSON object";
    return result;
  }
  {
    const Value* version = value.find("manifest_version");
    auto v = version != nullptr ? version->as_i64() : std::nullopt;
    if (!v.has_value() || *v != 1) {
      result.error = "unsupported manifest_version";
      result.diagnostics.push_back(ManifestDiagnostic{
          "manifest_version", "E-LOAD-01",
          "manifest_version is required and only version 1 is accepted"});
      return result;
    }
  }
  const Value* identity = value.find("identity");
  if (identity == nullptr || !identity->is_object()) {
    result.error = "manifest identity partition is required";
    result.diagnostics.push_back(ManifestDiagnostic{
        "identity", "E-LOAD-01", "identity partition is missing or not an object"});
    return result;
  }
  Manifest manifest;
  const Value* id = identity->find("id");
  if (id == nullptr || !id->is_string() || id->as_string()->empty()) {
    result.error = "manifest identity.id must be a non-empty string";
    result.diagnostics.push_back(ManifestDiagnostic{
        "identity", "E-LOAD-01", "identity.id is missing or invalid"});
    return result;
  }
  manifest.id = *id->as_string();
  manifest.name = manifest.id;
  if (const Value* name = identity->find("name")) {
    if (name->is_string() && !name->as_string()->empty()) {
      manifest.name = *name->as_string();
    } else {
      result.diagnostics.push_back(ManifestDiagnostic{
          "identity", "E-LOAD-01", "identity.name ignored (not a non-empty string)"});
    }
  }
  manifest.version = "0.0.0";
  if (const Value* ver = identity->find("version")) {
    if (ver->is_string() && !ver->as_string()->empty()) {
      manifest.version = *ver->as_string();
    } else {
      result.diagnostics.push_back(ManifestDiagnostic{
          "identity", "E-LOAD-01", "identity.version ignored (not a non-empty string)"});
    }
  }

  if (const Value* libraries = value.find("libraries")) {
    if (!libraries->is_array()) {
      result.diagnostics.push_back(ManifestDiagnostic{
          "libraries", "E-LOAD-01", "libraries partition must be an array"});
    } else {
      std::size_t index = 0;
      for (const auto& item : *libraries->as_array()) {
        auto drop = [&](const std::string& why) {
          result.diagnostics.push_back(ManifestDiagnostic{
              "libraries", "E-LOAD-01",
              "dropping libraries entry " + std::to_string(index) + ": " + why});
        };
        if (!item.is_object()) {
          drop("entry is not an object");
          ++index;
          continue;
        }
        const Value* library = item.find("library");
        if (library == nullptr || !library->is_string() ||
            library->as_string()->empty()) {
          drop("library must be a non-empty string");
          ++index;
          continue;
        }
        LibraryVariant variant;
        variant.library = *library->as_string();
        bool valid = true;
        if (const Value* tags = item.find("tags")) {
          if (!tags->is_array()) {
            drop("tags must be an array");
            valid = false;
          } else {
            for (const auto& tag : *tags->as_array()) {
              if (!tag.is_string() || tag.as_string()->empty()) {
                drop("tags entries must be non-empty strings");
                valid = false;
                break;
              }
              variant.tags.push_back(*tag.as_string());
            }
          }
        }
        if (valid) {
          if (const Value* digest = item.find("sha256")) {
            if (!digest->is_string() || !is_valid_digest_value(*digest->as_string())) {
              drop("sha256 must be sha256:<64 lowercase hex> (or bare lowercase hex)");
              valid = false;
            } else {
              variant.sha256 = *digest->as_string();
            }
          }
        }
        if (valid) manifest.libraries.push_back(std::move(variant));
        ++index;
      }
    }
  }

  manifest.include_patterns =
      parse_string_array(value.find("include"), "include", result.diagnostics);
  manifest.exclude_patterns =
      parse_string_array(value.find("exclude"), "exclude", result.diagnostics);
  manifest.capabilities = parse_string_array(value.find("capabilities"),
                                             "capabilities", result.diagnostics);

  result.manifest = std::move(manifest);
  return result;
}

ManifestParseResult parse_manifest(std::string_view json_text) {
  auto parsed = runtime::parse_json(json_text);
  if (!parsed.ok()) {
    ManifestParseResult result;
    result.error = parsed.error ? parsed.error->message : "manifest parse failed";
    result.diagnostics.push_back(ManifestDiagnostic{
        "manifest", "E-LOAD-01", result.error.value_or("parse failed")});
    return result;
  }
  return parse_manifest_value(*parsed.value);
}

VariantSelection select_variant(const Manifest& manifest,
                                const std::vector<std::string>& host_tags) {
  VariantSelection selection;
  std::size_t best_tag_count = 0;
  bool have_best = false;
  for (const auto& variant : manifest.libraries) {
    if (!host_has_all(host_tags, variant.tags)) continue;
    if (!have_best || variant.tags.size() > best_tag_count) {
      selection.variant = variant;
      selection.matched = true;
      best_tag_count = variant.tags.size();
      have_best = true;
    }
  }
  return selection;
}

GateDecision evaluate_gate(const Manifest& manifest,
                           const std::vector<std::string>& host_include,
                           const std::vector<std::string>& host_exclude) {
  if (matches_any(host_exclude, manifest.id) ||
      matches_any(manifest.exclude_patterns, manifest.id)) {
    return GateDecision::SkipExcluded;
  }
  const std::vector<std::string>& include =
      host_include.empty() ? manifest.include_patterns : host_include;
  if (!include.empty() && !matches_any(include, manifest.id)) {
    return GateDecision::SkipNotIncluded;
  }
  return GateDecision::Include;
}

}  // namespace zeta::framework
