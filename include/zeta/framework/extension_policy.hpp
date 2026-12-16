#pragma once

// Extension review policy (IF-02/IF-03 gate): origin classes,
// capability whitelist, digest requirement, and trusted/untrusted
// diversion decided before any library is loaded in process.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "zeta/framework/contribution.hpp"

namespace zeta::framework {

// Origin classes mirror the five TS origin values (plus openness:
// callers may carry any other string in the TS union, C++ enumerates
// the five named ones).
enum class ExtensionOrigin { Builtin, User, Project, Remote, Generated };

const char* extension_origin_name(ExtensionOrigin origin);

// What happens to an untrusted extension: deny it, or divert it to the
// sandbox track. The default is deny, matching the TS default policy.
enum class UntrustedPolicy { Deny, Sandbox };

const char* untrusted_policy_name(UntrustedPolicy policy);

// The TS default capability whitelist (DEFAULT_EXTENSION_POLICY).
const std::vector<std::string>& default_allowed_capabilities();

enum class PolicyDecision { AllowInProcess, AllowSandboxed, Deny };

const char* policy_decision_name(PolicyDecision decision);

struct ExtensionPolicyInput {
  ExtensionOrigin origin = ExtensionOrigin::User;
  std::vector<std::string> capabilities;
  std::vector<std::string> allowed_capabilities;
  bool trusted = false;
  bool digest_required = true;
  bool digest_present = false;
  UntrustedPolicy untrusted = UntrustedPolicy::Deny;
};

struct ExtensionPolicyResult {
  PolicyDecision decision = PolicyDecision::Deny;
  std::string reason;
  bool allowed_in_process() const {
    return decision == PolicyDecision::AllowInProcess;
  }
};

ExtensionPolicyResult review_extension(const ExtensionPolicyInput& input);

// Canonical digest format is "sha256:" followed by 64 lowercase hex
// characters. A bare 64-character lowercase hex string is accepted as
// an explicitly documented legacy dual format. Uppercase hex and any
// other shape are invalid.
bool valid_digest_format(std::string_view digest);
std::optional<std::string> parse_digest_hex(std::string_view digest);

inline constexpr EvaluateLimits kDefaultEvaluateLimits{};

struct ExtensionReviewConfig {
  bool trusted = false;
  UntrustedPolicy untrusted = UntrustedPolicy::Deny;
  bool digest_required = true;
  std::vector<std::string> allowed_capabilities = default_allowed_capabilities();
  ExtensionOrigin origin = ExtensionOrigin::User;
  EvaluateLimits limits = kDefaultEvaluateLimits;
};

}  // namespace zeta::framework
