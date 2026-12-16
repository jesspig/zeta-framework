#include "zeta/framework/extension_policy.hpp"

#include <algorithm>

namespace zeta::framework {

const char* extension_origin_name(ExtensionOrigin origin) {
  switch (origin) {
    case ExtensionOrigin::Builtin: return "builtin";
    case ExtensionOrigin::User: return "user";
    case ExtensionOrigin::Project: return "project";
    case ExtensionOrigin::Remote: return "remote";
    case ExtensionOrigin::Generated: return "generated";
  }
  return "unknown";
}

const char* untrusted_policy_name(UntrustedPolicy policy) {
  switch (policy) {
    case UntrustedPolicy::Deny: return "deny";
    case UntrustedPolicy::Sandbox: return "sandbox";
  }
  return "unknown";
}

const std::vector<std::string>& default_allowed_capabilities() {
  static const std::vector<std::string> capabilities = {
      "tools:read",     "tools:write",  "tools:shell",  "events:on",
      "events:emit",    "prompt:section", "tool:wrap",  "task:run",
      "service:provide", "resources:read", "model:invoke", "effects:emit",
  };
  return capabilities;
}

const char* policy_decision_name(PolicyDecision decision) {
  switch (decision) {
    case PolicyDecision::AllowInProcess: return "allow-in-process";
    case PolicyDecision::AllowSandboxed: return "allow-sandboxed";
    case PolicyDecision::Deny: return "deny";
  }
  return "unknown";
}

ExtensionPolicyResult review_extension(const ExtensionPolicyInput& input) {
  // Builtin extensions bypass every gate, as in the TS policy.
  if (input.origin == ExtensionOrigin::Builtin) {
    return ExtensionPolicyResult{PolicyDecision::AllowInProcess, "BUILTIN"};
  }
  for (const auto& capability : input.capabilities) {
    const bool granted = std::find(input.allowed_capabilities.begin(),
                                   input.allowed_capabilities.end(),
                                   capability) !=
                         input.allowed_capabilities.end();
    if (!granted) {
      return ExtensionPolicyResult{
          PolicyDecision::Deny,
          "CAPABILITY_NOT_ALLOWED: " + capability};
    }
  }
  if (input.digest_required && !input.digest_present) {
    return ExtensionPolicyResult{PolicyDecision::Deny, "DIGEST_REQUIRED"};
  }
  if (input.trusted) {
    return ExtensionPolicyResult{PolicyDecision::AllowInProcess, "TRUSTED"};
  }
  if (input.untrusted == UntrustedPolicy::Sandbox) {
    return ExtensionPolicyResult{
        PolicyDecision::AllowSandboxed, "UNTRUSTED_SANDBOXED"};
  }
  return ExtensionPolicyResult{PolicyDecision::Deny, "UNTRUSTED_DISABLED"};
}

namespace {

bool is_lower_hex64(std::string_view text) {
  if (text.size() != 64) return false;
  for (char c : text) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!ok) return false;
  }
  return true;
}

}  // namespace

bool valid_digest_format(std::string_view digest) {
  const std::string_view prefix = "sha256:";
  if (digest.rfind(prefix, 0) == 0) {
    return is_lower_hex64(digest.substr(prefix.size()));
  }
  return is_lower_hex64(digest);
}

std::optional<std::string> parse_digest_hex(std::string_view digest) {
  const std::string_view prefix = "sha256:";
  if (digest.rfind(prefix, 0) == 0) {
    const std::string_view hex = digest.substr(prefix.size());
    if (!is_lower_hex64(hex)) return std::nullopt;
    return std::string(hex);
  }
  if (!is_lower_hex64(digest)) return std::nullopt;
  return std::string(digest);
}

}  // namespace zeta::framework
