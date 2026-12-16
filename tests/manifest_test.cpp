#include "test_framework.hpp"

#include "zeta/framework/manifest.hpp"

using namespace zeta::framework;

namespace {

const char* kManifest = R"JSON({
  "manifest_version": 1,
  "identity": {"id": "ext.alpha", "name": "Alpha", "version": "1.2.0"},
  "libraries": [
    {"tags": [], "library": "alpha-generic.dll"},
    {"tags": ["windows"], "library": "alpha-win.dll",
     "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
    {"tags": ["windows", "x64"], "library": "alpha-win-x64.dll"},
    {"tags": ["windows", "x64"], "library": "alpha-win-x64-second.dll"},
    {"tags": ["linux", "x64"], "library": "alpha-linux-x64.dll"},
    {"tags": ["windows"], "library": 42},
    {"library": "no-tags-entry.dll", "sha256": "not-hex"}
  ],
  "include": ["ext.*", 7],
  "exclude": ["ext.bad"]
})JSON";

Manifest sample() {
  auto r = parse_manifest(kManifest);
  CHECK(r.ok());
  CHECK(r.manifest.has_value() ? true : false);
  return r.manifest.value_or(Manifest{});
}

}  // namespace

int main() {
  // Glob matcher.
  CHECK(glob_match("ext.*", "ext.alpha"));
  CHECK(glob_match("ext.*", "ext."));
  CHECK(!glob_match("ext.*", "other.alpha"));
  CHECK(glob_match("a?c", "abc"));
  CHECK(!glob_match("a?c", "ac"));
  CHECK(glob_match("*", "anything"));
  CHECK(glob_match("*.dll", "x.dll"));
  CHECK(!glob_match("*.dll", "x.so"));
  CHECK(glob_match("a*c*e", "abcde"));
  CHECK(!glob_match("a*c*e", "abde"));
  CHECK(!glob_match("a*c*e", "abdf"));
  CHECK(glob_match("", ""));
  CHECK(!glob_match("", "x"));
  CHECK(glob_match("plain", "plain"));

  // Parse: valid items survive, invalid items drop with diagnostics.
  auto parsed = parse_manifest(kManifest);
  CHECK(parsed.ok());
  CHECK(parsed.error == std::nullopt);
  if (parsed.ok()) {
    const Manifest& m = *parsed.manifest;
    CHECK_EQ(m.id, std::string("ext.alpha"));
    CHECK_EQ(m.name, std::string("Alpha"));
    CHECK_EQ(m.version, std::string("1.2.0"));
    // 7 library entries in, 2 invalid dropped, 5 survive in order.
    CHECK_EQ(m.libraries.size(), std::size_t{5});
    if (m.libraries.size() == 5) {
      CHECK_EQ(m.libraries[0].library, std::string("alpha-generic.dll"));
      CHECK_EQ(m.libraries[4].library, std::string("alpha-linux-x64.dll"));
      CHECK_EQ(m.libraries[1].sha256.size(), std::size_t{64});
    }
    // Include keeps the valid pattern, drops the numeric entry.
    CHECK_EQ(m.include_patterns.size(), std::size_t{1});
    CHECK_EQ(m.exclude_patterns.size(), std::size_t{1});
    CHECK(!parsed.diagnostics.empty());
    bool saw_libraries_diag = false;
    bool saw_include_diag = false;
    for (const auto& d : parsed.diagnostics) {
      CHECK_EQ(d.code, std::string("E-LOAD-01"));
      if (d.partition == "libraries") saw_libraries_diag = true;
      if (d.partition == "include") saw_include_diag = true;
    }
    CHECK(saw_libraries_diag);
    CHECK(saw_include_diag);
  }

  // Parse failures: non-object, missing identity, bad id, bad version.
  CHECK(!parse_manifest("[]").ok());
  CHECK(!parse_manifest("{\"manifest_version\":2,\"identity\":{\"id\":\"x\"}}").ok());
  CHECK(!parse_manifest("{\"libraries\":[]}").ok());
  CHECK(!parse_manifest("{\"identity\":{\"name\":\"x\"}}").ok());
  CHECK(!parse_manifest("{\"identity\":{\"id\":\"\"}}").ok());
  CHECK(!parse_manifest("{broken").ok());

  // Defaults for optional identity fields.
  {
    auto r = parse_manifest("{\"manifest_version\":1,\"identity\":{\"id\":\"only-id\"}}");
    CHECK(r.ok());
    if (r.ok()) {
      CHECK_EQ(r.manifest->name, std::string("only-id"));
      CHECK_EQ(r.manifest->version, std::string("0.0.0"));
      CHECK(r.manifest->libraries.empty());
    }
  }

  // manifest_version is required (exact-match acceptance).
  CHECK(!parse_manifest("{\"identity\":{\"id\":\"no-version\"}}").ok());
  // Empty-string tags invalidate their variant; uppercase digest
  // is invalid under the canonical format.
  {
    auto r = parse_manifest(
        "{\"manifest_version\":1,\"identity\":{\"id\":\"ext.edge\"},"
        "\"libraries\":["
        "{\"tags\":[\"\"],\"library\":\"empty-tag.dll\"},"
        "{\"tags\":[],\"library\":\"upper.dll\","
        "\"sha256\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\"},"
        "{\"tags\":[],\"library\":\"good.dll\"}]}");
    CHECK(r.ok());
    if (r.ok()) {
      CHECK_EQ(r.manifest->libraries.size(), std::size_t{1});
      if (!r.manifest->libraries.empty()) {
        CHECK_EQ(r.manifest->libraries[0].library, std::string("good.dll"));
      }
    }
  }
  const Manifest manifest = sample();

  // Variant selection: most tags wins, tie keeps the first declared.
  {
    const std::vector<std::string> host = {"windows", "x64"};
    auto sel = select_variant(manifest, host);
    CHECK(sel.matched);
    if (sel.variant) CHECK_EQ(sel.variant->library, std::string("alpha-win-x64.dll"));
  }
  {
    const std::vector<std::string> host = {"windows"};
    auto sel = select_variant(manifest, host);
    CHECK(sel.matched);
    if (sel.variant) CHECK_EQ(sel.variant->library, std::string("alpha-win.dll"));
  }
  {
    const std::vector<std::string> host = {"linux", "x64"};
    auto sel = select_variant(manifest, host);
    CHECK(sel.matched);
    if (sel.variant) CHECK_EQ(sel.variant->library, std::string("alpha-linux-x64.dll"));
  }
  {
    // Empty host tags: only the untagged generic variant is eligible.
    const std::vector<std::string> host;
    auto sel = select_variant(manifest, host);
    CHECK(sel.matched);
    if (sel.variant) CHECK_EQ(sel.variant->library, std::string("alpha-generic.dll"));
  }
  {
    // No eligible variant -> skipped semantics, not a failure value.
    Manifest only_tagged;
    only_tagged.id = "ext.only";
    only_tagged.libraries.push_back(
        LibraryVariant{{"plan9"}, "only.dll", ""});
    const std::vector<std::string> host = {"windows"};
    auto sel = select_variant(only_tagged, host);
    CHECK(!sel.matched);
    CHECK(!sel.variant.has_value());
  }

  // Gate: manifest include/exclude, then host overrides.
  {
    const std::vector<std::string> none;
    CHECK(evaluate_gate(manifest, none, none) == GateDecision::Include);
  }
  {
    Manifest bad = manifest;
    bad.id = "ext.bad";
    const std::vector<std::string> none;
    CHECK(evaluate_gate(bad, none, none) == GateDecision::SkipExcluded);
  }
  {
    Manifest other = manifest;
    other.id = "other.thing";
    const std::vector<std::string> none;
    CHECK(evaluate_gate(other, none, none) == GateDecision::SkipNotIncluded);
  }
  {
    // Host include replaces the manifest list when non-empty.
    const std::vector<std::string> host_include = {"other.*"};
    CHECK(evaluate_gate(manifest, host_include, {}) == GateDecision::SkipNotIncluded);
    Manifest other = manifest;
    other.id = "other.thing";
    other.exclude_patterns.clear();
    CHECK(evaluate_gate(other, host_include, {}) == GateDecision::Include);
  }
  {
    // Host exclude wins even when included.
    const std::vector<std::string> host_include = {"ext.*"};
    const std::vector<std::string> host_exclude = {"ext.alpha"};
    CHECK(evaluate_gate(manifest, host_include, host_exclude) ==
          GateDecision::SkipExcluded);
  }

  // Load state names are stable strings for registries and logs.
  CHECK_EQ(std::string(load_state_name(LoadState::Discovered)), std::string("discovered"));
  CHECK_EQ(std::string(load_state_name(LoadState::Loaded)), std::string("loaded"));
  CHECK_EQ(std::string(load_state_name(LoadState::Active)), std::string("active"));
  CHECK_EQ(std::string(load_state_name(LoadState::Skipped)), std::string("skipped"));
  CHECK_EQ(std::string(load_state_name(LoadState::Failed)), std::string("failed"));

  return zftest::finish();
}