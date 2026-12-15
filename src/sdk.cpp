#include "zeta/framework/sdk.hpp"

#include <stdexcept>

#include "zeta/runtime/json.hpp"

namespace zeta::framework {

ExtensionBuilder& ExtensionBuilder::contribute(ContributionKind kind,
                                               std::string name, Value payload) {
  Contribution contribution;
  contribution.kind = kind;
  contribution.name = std::move(name);
  contribution.payload = std::move(payload);
  contributions_.push_back(std::move(contribution));
  return *this;
}

ExtensionBuilder& ExtensionBuilder::contribute(std::string kind_name,
                                               std::string name, Value payload) {
  const auto kind = contribution_kind_from_name(kind_name);
  if (!kind.has_value()) {
    throw std::invalid_argument("unknown contribution kind: " + kind_name);
  }
  return contribute(*kind, std::move(name), std::move(payload));
}

namespace detail {

ExtensionBuilder& builder_instance(ExtensionBuilder& (*describe)()) {
  static ExtensionBuilder& instance = describe();
  return instance;
}

int extension_entry_init(const ExtensionBuilder& builder,
                         const zeta_host_services* host) {
  if (host == nullptr || host->register_contribution == nullptr) return -1;
  for (const auto& contribution : builder.contributions()) {
    auto payload_text = runtime::serialize_json(contribution.payload);
    if (!payload_text.ok()) continue;
    char error_buffer[256] = {};
    // Per-item failures are the host callback's business; init as a
    // whole succeeds when the host accepted the conversation.
    host->register_contribution(
        host->ctx, contribution_kind_name(contribution.kind),
        contribution.name.c_str(), payload_text.text->c_str(), error_buffer,
        sizeof(error_buffer));
  }
  return 0;
}

int extension_entry_shutdown() { return 0; }

}  // namespace detail
}  // namespace zeta::framework
