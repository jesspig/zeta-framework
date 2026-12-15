#include "zeta/framework/sdk.hpp"

using namespace zeta::framework;

namespace {

ExtensionBuilder& describe_downstream() {
  static ExtensionBuilder builder("ext.downstream");
  builder.contribute(
      ContributionKind::Service, "downstream.echo",
      Value::object({{"interface", Value::string("downstream.echo")}}));
  return builder;
}

}  // namespace

ZETA_EXTENSION_ENTRY(describe_downstream)
