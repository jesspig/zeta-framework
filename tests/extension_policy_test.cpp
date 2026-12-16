#include "test_framework.hpp"

#include "zeta/framework/extension_policy.hpp"

using namespace zeta::framework;

namespace {

ExtensionPolicyInput base() {
  ExtensionPolicyInput input;
  input.origin = ExtensionOrigin::User;
  input.digest_present = true;
  return input;
}

}  // namespace

int main() {
  // Origin and decision names are stable strings.
  CHECK_EQ(std::string(extension_origin_name(ExtensionOrigin::Builtin)), std::string("builtin"));
  CHECK_EQ(std::string(extension_origin_name(ExtensionOrigin::User)), std::string("user"));
  CHECK_EQ(std::string(extension_origin_name(ExtensionOrigin::Project)), std::string("project"));
  CHECK_EQ(std::string(extension_origin_name(ExtensionOrigin::Remote)), std::string("remote"));
  CHECK_EQ(std::string(extension_origin_name(ExtensionOrigin::Generated)), std::string("generated"));
  CHECK_EQ(std::string(untrusted_policy_name(UntrustedPolicy::Deny)), std::string("deny"));
  CHECK_EQ(std::string(untrusted_policy_name(UntrustedPolicy::Sandbox)), std::string("sandbox"));
  CHECK_EQ(std::string(policy_decision_name(PolicyDecision::AllowInProcess)), std::string("allow-in-process"));
  CHECK_EQ(std::string(policy_decision_name(PolicyDecision::AllowSandboxed)), std::string("allow-sandboxed"));
  CHECK_EQ(std::string(policy_decision_name(PolicyDecision::Deny)), std::string("deny"));

  // Default limits mirror the TS evaluate limits anchor.
  CHECK_EQ(kDefaultEvaluateLimits.max_contributions, std::size_t{200});

  // Digest required by default: missing digest denies first.
  {
    auto input = base();
    input.digest_present = false;
    auto result = review_extension(input);
    CHECK(result.decision == PolicyDecision::Deny);
    CHECK_EQ(result.reason, std::string("DIGEST_REQUIRED"));
  }
  // Opting out of the digest requirement allows the review to proceed.
  {
    auto input = base();
    input.digest_present = false;
    input.digest_required = false;
    input.trusted = true;
    CHECK(review_extension(input).allowed_in_process());
  }
  // Trusted with digest present loads in process.
  {
    auto input = base();
    input.trusted = true;
    auto result = review_extension(input);
    CHECK(result.allowed_in_process());
  }
  // Untrusted defaults to deny (TS default policy).
  {
    auto input = base();
    input.trusted = false;
    auto result = review_extension(input);
    CHECK(result.decision == PolicyDecision::Deny);
    CHECK_EQ(result.reason, std::string("UNTRUSTED_DISABLED"));
  }
  // Untrusted diverts to the sandbox track when the policy says so.
  {
    auto input = base();
    input.trusted = false;
    input.untrusted = UntrustedPolicy::Sandbox;
    auto result = review_extension(input);
    CHECK(result.decision == PolicyDecision::AllowSandboxed);
  }
  // Builtin origin bypasses capability, digest and trust gates.
  {
    auto input = base();
    input.origin = ExtensionOrigin::Builtin;
    input.digest_present = false;
    input.capabilities = {"not.allowed"};
    input.trusted = false;
    auto result = review_extension(input);
    CHECK(result.allowed_in_process());
    CHECK_EQ(result.reason, std::string("BUILTIN"));
  }
  // Capability check runs before the digest check (TS order).
  {
    auto input = base();
    input.digest_present = false;
    input.capabilities = {"network.outbound"};
    input.allowed_capabilities = {"fs.read"};
    auto result = review_extension(input);
    CHECK(result.decision == PolicyDecision::Deny);
    CHECK(result.reason.find("network.outbound") != std::string::npos);
  }
  // Ungranted capabilities deny even for trusted extensions.
  {
    auto input = base();
    input.trusted = true;
    input.capabilities = {"network.outbound"};
    input.allowed_capabilities = {"fs.read"};
    auto result = review_extension(input);
    CHECK(result.decision == PolicyDecision::Deny);
    CHECK(result.reason.find("network.outbound") != std::string::npos);
  }
  // Granted capabilities pass the capability gate.
  {
    auto input = base();
    input.trusted = true;
    input.capabilities = {"fs.read"};
    input.allowed_capabilities = {"fs.read", "fs.write"};
    CHECK(review_extension(input).allowed_in_process());
  }

  // Canonical digest format: sha256:<64 lowercase hex>.
  const std::string hex64(64, 'a');
  CHECK(valid_digest_format("sha256:" + hex64));
  // Bare lowercase hex is the documented legacy dual format.
  CHECK(valid_digest_format(hex64));
  CHECK(!valid_digest_format("sha256:" + std::string(64, 'A')));
  CHECK(!valid_digest_format(std::string(64, 'A')));
  CHECK(!valid_digest_format("sha256:" + std::string(63, 'a')));
  CHECK(!valid_digest_format("sha256:" + std::string(65, 'a')));
  CHECK(!valid_digest_format("md5:" + hex64));
  CHECK(!valid_digest_format(""));
  CHECK(!valid_digest_format("sha256:not-hex"));

  // parse_digest_hex extracts the hex part for accepted formats.
  {
    auto parsed = parse_digest_hex("sha256:" + hex64);
    CHECK(parsed.has_value());
    if (parsed) CHECK_EQ(*parsed, hex64);
    auto legacy = parse_digest_hex(hex64);
    CHECK(legacy.has_value());
    if (legacy) CHECK_EQ(*legacy, hex64);
    CHECK(!parse_digest_hex(std::string(64, 'A')).has_value());
    CHECK(!parse_digest_hex("sha256:xyz").has_value());
  }

  // Config defaults mirror the TS default policy: digest required,
  // untrusted denied, and the default capability whitelist installed.
  {
    ExtensionReviewConfig config;
    CHECK(config.digest_required);
    CHECK(!config.trusted);
    CHECK(config.untrusted == UntrustedPolicy::Deny);
    CHECK(config.origin == ExtensionOrigin::User);
    CHECK_EQ(config.allowed_capabilities.size(), std::size_t{12});
    CHECK_EQ(config.allowed_capabilities,
             default_allowed_capabilities());
    CHECK_EQ(config.limits.max_contributions, std::size_t{200});
    CHECK_EQ(default_allowed_capabilities().front(),
             std::string("tools:read"));
  }

  return zftest::finish();
}
