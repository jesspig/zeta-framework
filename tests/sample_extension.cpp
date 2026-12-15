#include "zeta/framework/sdk.hpp"

using namespace zeta::framework;

namespace {

ExtensionBuilder& describe_sample() {
  static ExtensionBuilder builder("ext.sample");
  builder.contribute(
      ContributionKind::Coeffect, "sample.enabled",
      Value::object({{"key", Value::string("sample.enabled")},
                     {"value", Value::boolean(true)}}));
  builder.contribute(
      ContributionKind::Fiber, "sample-fiber",
      Value::object({{"name", Value::string("sample-fiber")}}));
  builder.contribute(
      ContributionKind::Service, "sample.echo",
      Value::object({{"interface", Value::string("sample.echo")}}));
  builder.contribute(
      ContributionKind::Resource, "sample-skill",
      Value::object({{"category", Value::string("skills")},
                     {"content", Value::string("sample skill body")}}));
  builder.contribute(
      ContributionKind::Command, "sample.ping",
      Value::object({{"id", Value::string("sample.ping")}}));
  builder.contribute(
      ContributionKind::Observer, "sample-observer",
      Value::object({{"event", Value::string("sample.event")}}));
  return builder;
}

}  // namespace

ZETA_EXTENSION_ENTRY(describe_sample)
