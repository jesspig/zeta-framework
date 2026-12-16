#pragma once

// Extension manifest (IF-02): four partitions, per-item validation,
// libraries variant selection and the include/exclude gate.
//
// Partitions (top-level JSON keys):
//   identity   {id (required), name, version}
//   libraries  [{tags: [..], library: "<path or name>", sha256: "<hex64?>"}
//               ...]   one entry per build variant
//   include    ["glob", ...]  id patterns that must match
//   exclude    ["glob", ...]  id patterns that must not match
//   capabilities ["...", ...] declared capabilities for the loader
//              review gate (metadata, not a fifth partition)
//
// The four-partition shape and tag-count variant selection have no
// TS counterpart; they are registered as a C++ extension pending
// approval in docs/translation-alignment.md (F-05). manifest_version
// is required and must be 1 (exact-match acceptance). Variant sha256
// uses the canonical "sha256:<64 lowercase hex>" format; a bare
// 64-character lowercase hex string is accepted as a documented
// legacy dual format. Uppercase hex is invalid.
//
// Validation is per item: a malformed libraries entry or pattern is
// dropped with a diagnostic while the rest of the manifest survives.
// A missing or invalid identity, or an unsupported manifest_version,
// fails the whole parse.
//
// Variant selection (DR-04): a variant matches when every one of its
// tags is present in the host tag set. The matching variant with the
// most tags wins; ties go to the first declared. No match means the
// extension is skipped, never failed.
//
// Gate: effective include patterns are the host list when non-empty,
// otherwise the manifest list. Exclusion (host or manifest) always
// wins over inclusion; a non-match on a non-empty include list skips.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "zeta/framework/objects.hpp"

namespace zeta::framework {

enum class LoadState { Discovered, Loaded, Active, Skipped, Failed };

const char* load_state_name(LoadState state);

struct ManifestDiagnostic {
  std::string partition;
  std::string code = "E-LOAD-01";
  std::string message;
};

struct LibraryVariant {
  std::vector<std::string> tags;
  std::string library;
  std::string sha256;
};

struct Manifest {
  std::string id;
  std::string name;
  std::string version;
  std::vector<LibraryVariant> libraries;
  std::vector<std::string> include_patterns;
  std::vector<std::string> exclude_patterns;
  std::vector<std::string> capabilities;
};

struct ManifestParseResult {
  std::optional<Manifest> manifest;
  std::vector<ManifestDiagnostic> diagnostics;
  std::optional<std::string> error;
  bool ok() const { return manifest.has_value(); }
};

ManifestParseResult parse_manifest_value(const Value& value);
ManifestParseResult parse_manifest(std::string_view json_text);

// Glob match: '*' matches any (possibly empty) run, '?' one character.
bool glob_match(std::string_view pattern, std::string_view value);

struct VariantSelection {
  std::optional<LibraryVariant> variant;
  bool matched = false;
};

VariantSelection select_variant(const Manifest& manifest,
                                const std::vector<std::string>& host_tags);

enum class GateDecision { Include, SkipExcluded, SkipNotIncluded };

GateDecision evaluate_gate(const Manifest& manifest,
                           const std::vector<std::string>& host_include,
                           const std::vector<std::string>& host_exclude);

}  // namespace zeta::framework
