#include "zeta/framework/hmr.hpp"

#include <algorithm>
#include <atomic>
#include <stdexcept>

namespace zeta::framework {

ComponentRegistry::ComponentRegistry(std::function<std::string()> next_uid)
    : next_uid_(std::move(next_uid)) {
  if (!next_uid_)
    next_uid_ = [] {
      static std::atomic<std::uint64_t> seed{0};
      return "component:" + std::to_string(++seed);
    };
}

ComponentRegistry::Node ComponentRegistry::publish(Node node, Node previous) {
  if (previous) nodes_.erase(previous->component);
  nodes_[node->component] = index_[*node->identity.uid] = node;
  auto snapshot = *listeners_;
  for (auto& [id, listener] : snapshot) listener(node, previous);
  return node;
}

ComponentRegistry::Node ComponentRegistry::add(ComponentHandle component,
                                               ComponentIdentity identity) {
  if (get(component))
    throw std::invalid_argument("COMPONENT_ALREADY_REGISTERED");
  if (!identity.uid) identity.uid = next_uid_();
  if (by_uid(*identity.uid))
    throw std::invalid_argument("DUPLICATE_COMPONENT_UID");
  return publish(
      std::make_shared<ComponentNode>(std::move(identity), component, 0), {});
}

ComponentRegistry::Node ComponentRegistry::replace(
    ComponentHandle component, ComponentHandle replacement) {
  auto previous = get(component);
  if (!previous) throw std::invalid_argument("UNREGISTERED_COMPONENT");
  if (get(replacement))
    throw std::invalid_argument("COMPONENT_ALREADY_REGISTERED");
  return publish(std::make_shared<ComponentNode>(
                     previous->identity, replacement, previous->revision + 1),
                 previous);
}

ComponentRegistry::Node ComponentRegistry::get(
    ComponentHandle component) const {
  auto it = nodes_.find(component);
  return it == nodes_.end() ? nullptr : it->second;
}

ComponentRegistry::Node ComponentRegistry::by_uid(
    const std::string& uid) const {
  auto it = index_.find(uid);
  return it == index_.end() ? nullptr : it->second;
}

std::uint64_t ComponentRegistry::revision_of(ComponentHandle component) const {
  auto node = get(component);
  return node ? node->revision : 0;
}

std::function<void()> ComponentRegistry::watch(Listener listener) {
  auto id = ++sequence_;
  listeners_->emplace(id, std::move(listener));
  return [weak = std::weak_ptr(listeners_), id] {
    if (auto listeners = weak.lock()) listeners->erase(id);
  };
}

std::vector<StagedPlugin> PluginTransaction::stage(
    std::vector<StagedPlugin> inputs) {
  auto current = generation();
  for (auto& entry : inputs) entry.generation = current;
  staged_.insert(staged_.end(), inputs.begin(), inputs.end());
  return inputs;
}

std::vector<std::pair<StagedPlugin, std::string>> PluginTransaction::validate(
    std::optional<std::vector<Rule>> rules) const {
  std::vector<std::pair<StagedPlugin, std::string>> issues;
  for (const auto& entry : staged_) {
    if (!rules) {
      if (entry.name.empty()) issues.emplace_back(entry, "NAME_REQUIRED");
      if (!entry.install) issues.emplace_back(entry, "INSTALL_REQUIRED");
    } else {
      for (auto& rule : *rules) {
        if (auto issue = rule(entry)) issues.emplace_back(entry, *issue);
      }
    }
  }
  return issues;
}

PluginCommitResult PluginTransaction::commit(Handler apply, Handler unapply,
                                             Installer install) {
  PluginCommitResult result;
  result.generation = generation();
  std::vector<StagedPlugin> fresh;
  for (auto& item : staged_) {
    (item.generation == result.generation ? fresh : result.stale)
        .push_back(std::move(item));
  }
  discard();
  std::stable_sort(fresh.begin(), fresh.end(),
                   [](auto& a, auto& b) { return a.order < b.order; });
  result.installed.reserve(fresh.size());
  try {
    for (auto& item : fresh) {
      auto dispose = install ? install(item) : item.install();
      result.installed.push_back({std::move(item), std::move(dispose)});
      apply(result.installed.back());
    }
  } catch (...) {
    result.error = std::current_exception();
    while (!result.installed.empty()) {
      auto& record = result.installed.back();
      if (unapply) unapply(record);
      record.dispose();
      result.rolled_back.push_back(std::move(record));
      result.installed.pop_back();
    }
  }
  return result;
}

}  // namespace zeta::framework
