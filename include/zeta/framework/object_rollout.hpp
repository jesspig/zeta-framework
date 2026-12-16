#pragma once
#include <functional>

#include "zeta/framework/objects.hpp"
namespace zeta::framework::objects {
using HostIds = std::vector<std::string>;
struct RolloutHost {
  std::string id;
  std::uint64_t generation;
  bool draining;
  double weight;
};
struct RolloutReport {
  HostIds canary, promoted, rolled_back, drained;
};
struct WorkLease {
  std::function<void()> release;
};
class Rollout {
 public:
  explicit Rollout(HostIds, std::uint64_t initial = 1);
  std::uint64_t generation() const;
  Generation previous_generation() const;
  std::string phase() const;
  std::vector<RolloutHost> hosts() const;
  std::uint64_t generation_for(const std::string&) const;
  bool route(const std::string&, std::uint64_t) const;
  RolloutReport begin_canary(HostIds, Generation target = {});
  RolloutReport promote();
  RolloutReport rollback();
  WorkLease acquire_work(const std::string&);
  HostIds drain(std::optional<std::string> host = {});
  void close();

 private:
  struct State;
  std::shared_ptr<State> state_;
};
}  // namespace zeta::framework::objects
