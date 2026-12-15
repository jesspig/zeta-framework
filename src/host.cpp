#include "zeta/framework/host.hpp"

#include <utility>

namespace zeta::framework {

FrameworkHost::FrameworkHost(std::vector<std::string> host_tags)
    : loader_(std::move(host_tags)),
      reconciler_(runtime_, loader_.contributions(), resources_) {}

FrameworkHost::~FrameworkHost() = default;

}  // namespace zeta::framework