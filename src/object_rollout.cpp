#include "zeta/framework/object_rollout.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>
namespace zeta::framework::objects {
struct Rollout::State {
  std::mutex mutex;
  std::condition_variable idle;
  bool closed = false;
  std::uint64_t generation = 0;
  Generation previous;
  std::string phase = "stable";
  std::vector<RolloutHost> hosts;
  std::map<std::string, std::size_t> work;
  void check() {
    if (closed) throw std::runtime_error("ROLLOUT_CLOSED");
  }
  RolloutHost& host(const std::string& id) {
    auto it = std::ranges::find(hosts, id, &RolloutHost::id);
    if (it == hosts.end()) throw std::runtime_error("UNKNOWN_ROLLOUT_HOST");
    return *it;
  }
};
Rollout::Rollout(HostIds ids, std::uint64_t initial)
    : state_(std::make_shared<State>()) {
  if (ids.empty()) throw std::runtime_error("INVALID_ROLLOUT_HOSTS");
  state_->generation = initial;
  for (auto& id : ids) {
    if (id.empty() || !state_->work.emplace(id, 0).second)
      throw std::runtime_error("INVALID_ROLLOUT_HOST");
    state_->hosts.push_back({id, initial, false, 1.0 / ids.size()});
  }
}
std::uint64_t Rollout::generation() const {
  std::lock_guard l(state_->mutex);
  return state_->generation;
}
Generation Rollout::previous_generation() const {
  std::lock_guard l(state_->mutex);
  return state_->previous;
}
std::string Rollout::phase() const {
  std::lock_guard l(state_->mutex);
  return state_->phase;
}
std::vector<RolloutHost> Rollout::hosts() const {
  std::lock_guard l(state_->mutex);
  return state_->hosts;
}
std::uint64_t Rollout::generation_for(const std::string& id) const {
  std::lock_guard l(state_->mutex);
  return state_->host(id).generation;
}
bool Rollout::route(const std::string& id, std::uint64_t gen) const {
  std::lock_guard l(state_->mutex);
  if (state_->closed || !state_->work.contains(id)) return false;
  auto& host = state_->host(id);
  return !host.draining && host.generation == gen;
}
RolloutReport Rollout::begin_canary(HostIds ids, Generation target) {
  std::lock_guard l(state_->mutex);
  state_->check();
  if (ids.empty()) throw std::runtime_error("INVALID_CANARY_HOSTS");
  for (auto& id : ids) state_->host(id);
  state_->previous = state_->generation;
  state_->generation = target.value_or(state_->generation + 1);
  state_->phase = "canary";
  for (auto& id : ids) state_->host(id).generation = state_->generation;
  RolloutReport report;
  report.canary = ids;
  return report;
}
RolloutReport Rollout::promote() {
  std::lock_guard l(state_->mutex);
  state_->check();
  RolloutReport r;
  for (auto& h : state_->hosts)
    if (h.generation != state_->generation) {
      h.generation = state_->generation;
      r.promoted.push_back(h.id);
    }
  state_->phase = "stable";
  return r;
}
RolloutReport Rollout::rollback() {
  std::lock_guard l(state_->mutex);
  state_->check();
  if (!state_->previous)
    throw std::runtime_error("ROLLOUT_NO_PREVIOUS_GENERATION");
  RolloutReport r;
  for (auto& h : state_->hosts)
    if (h.generation == state_->generation) {
      h.generation = *state_->previous;
      h.draining = true;
      r.rolled_back.push_back(h.id);
    }
  state_->generation = *state_->previous;
  state_->previous.reset();
  state_->phase = "rollback";
  return r;
}
WorkLease Rollout::acquire_work(const std::string& id) {
  std::lock_guard l(state_->mutex);
  state_->check();
  state_->host(id);
  ++state_->work.at(id);
  return {[s = state_, id, released = std::make_shared<bool>(false)] {
    std::lock_guard lock(s->mutex);
    if (*released) return;
    *released = true;
    --s->work.at(id);
    s->idle.notify_all();
  }};
}
HostIds Rollout::drain(std::optional<std::string> id) {
  std::unique_lock l(state_->mutex);
  state_->check();
  HostIds targets;
  for (auto& h : state_->hosts)
    if (h.draining && (!id || *id == h.id)) targets.push_back(h.id);
  for (auto& key : targets) {
    state_->idle.wait(l, [&] { return !state_->work.at(key); });
    state_->host(key).draining = false;
  }
  if (!targets.empty()) state_->phase = "stable";
  return targets;
}
void Rollout::close() {
  std::lock_guard l(state_->mutex);
  state_->closed = true;
}
}  // namespace zeta::framework::objects
