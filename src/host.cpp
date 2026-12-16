#include "zeta/framework/host.hpp"

#include <utility>

namespace zeta::framework {

FrameworkHost::FrameworkHost(std::vector<std::string> host_tags)
    : loader_(std::move(host_tags)),
      reconciler_(runtime_, loader_.contributions(), resources_) {}

FrameworkHost::~FrameworkHost() = default;

std::vector<FrameworkHost::TrackedRecord> FrameworkHost::tracked_records() const {
  std::vector<TrackedRecord> out;
  for (const auto& record : loader_.records()) {
    out.push_back(TrackedRecord{"in-process", record.id, record.state,
                                record.reason});
  }
  for (const auto& record : process_supervisor_.records()) {
    out.push_back(TrackedRecord{"out-of-process", record.id, record.state,
                                record.detail});
  }
  return out;
}

Context FrameworkHost::make_context(std::string realm) {
  return Context(runtime_, observability_.events(), std::move(realm));
}

}  // namespace zeta::framework