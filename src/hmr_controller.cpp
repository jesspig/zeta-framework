#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#include "zeta/framework/hmr.hpp"
#include "zeta/framework/watcher.hpp"

namespace zeta::framework {
namespace {
bool matches(const std::string& a, const std::string& b) {
  return a == b || a.ends_with("/" + b) || b.ends_with("/" + a);
}

void add_unique(HmrPaths& paths, const std::string& path) {
  if (std::find(paths.begin(), paths.end(), path) == paths.end())
    paths.push_back(path);
}

struct Target {
  const HmrUnit& unit;
  std::size_t partition;
  bool retry;
  std::string digest;
  HmrSnapshot previous;
  std::shared_ptr<HmrState> candidate;
};
}  // namespace

struct HmrController::Impl {
  HmrOptions options;
  HmrPaths entries, accepts, dirty, signed_order;
  HmrSignatures signed_files;
  ImportGraph graph;
  GraphAnalysis analysis;
  std::set<std::string> failed;
  std::map<std::string, HmrPaths> retained;
  std::map<std::string, HmrSnapshot> states;
  std::recursive_mutex state_mu;
  std::mutex mu;
  std::condition_variable cv;
  HmrQueue queue;
  bool closed = false;
  FileWatcher watcher;
  std::vector<std::exception_ptr> errors;
  std::optional<std::chrono::steady_clock::time_point> deadline;
  std::jthread timer;

  HmrSnapshot state(const std::string& id) const {
    return states.contains(id) ? states.at(id) : nullptr;
  }
  HmrResult transaction();
  void commit(std::vector<Target>& targets, const HmrPaths& paths,
              HmrResult& result);
  void retain(const HmrUnit& unit, const HmrPaths& paths) {
    auto& roots = retained[unit.id];
    roots.clear();
    for (auto& file : closure_of(graph, unit.entry)) {
      if (std::ranges::any_of(paths,
                              [&](auto& path) { return matches(file, path); }))
        roots.push_back(file);
    }
    if (roots.empty()) roots.push_back(normalize_path(unit.entry));
  }
};

HmrController::HmrController(HmrOptions options)
    : impl_(std::make_unique<Impl>()) {
  std::set<std::string> seen;
  for (auto& unit : options.units) {
    if (!seen.insert(unit.id).second)
      throw std::invalid_argument("DUPLICATE_HMR_UNIT");
    impl_->entries.push_back(unit.entry);
    impl_->accepts.push_back(unit.entry);
    impl_->accepts.insert(impl_->accepts.end(), unit.accepts.begin(),
                          unit.accepts.end());
  }
  impl_->graph = build_import_graph(impl_->entries, options.read_file);
  impl_->options = std::move(options);
  if (impl_->options.auto_watch) {
    auto root = impl_->options.root;
    if (!impl_->watcher.start(root, [this, root](const auto& events) {
          for (auto& event : events) {
            notify_file(std::filesystem::path(event.path)
                            .lexically_relative(root)
                            .generic_string());
          }
        }))
      throw std::runtime_error("HMR_WATCH_FAILED");
  }
}

HmrController::~HmrController() {
  close();
  if (impl_->timer.joinable()) impl_->timer.join();
  ready();
}

std::vector<std::exception_ptr> HmrController::errors() const {
  std::lock_guard lock(impl_->mu);
  auto all = impl_->watcher.errors();
  all.insert(all.end(), impl_->errors.begin(), impl_->errors.end());
  return all;
}

void HmrController::notify_file(const std::string& path) {
  std::lock_guard lock(impl_->mu);
  if (impl_->closed) return;
  add_unique(impl_->dirty, normalize_path(path));
  impl_->deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(impl_->options.debounce_ms);
  impl_->cv.notify_all();
  if (impl_->timer.joinable()) return;
  impl_->timer = std::jthread([this] {
    auto& p = *impl_;
    std::unique_lock guard(p.mu);
    while (!p.closed) {
      if (!p.deadline) {
        p.cv.wait(guard);
        continue;
      }
      auto deadline = *p.deadline;
      if (p.cv.wait_until(guard, deadline) != std::cv_status::timeout ||
          p.deadline != deadline || p.closed)
        continue;
      p.deadline.reset();
      guard.unlock();
      try {
        flush();
      } catch (...) {
        auto error = std::current_exception();
        {
          std::lock_guard record(p.mu);
          p.errors.push_back(error);
        }
        if (p.options.on_error) {
          try {
            p.options.on_error(error);
          } catch (...) {
            std::lock_guard record(p.mu);
            p.errors.push_back(std::current_exception());
          }
        }
      }
      guard.lock();
    }
  });
}

void HmrController::mark_dirty(const HmrPaths& files) {
  std::lock_guard lock(impl_->mu);
  if (!impl_->closed)
    for (auto& file : files) add_unique(impl_->dirty, normalize_path(file));
}

void HmrController::mark_dirty_signed(
    const std::vector<FileSignature>& signatures) {
  std::lock_guard lock(impl_->mu);
  if (impl_->closed) return;
  for (auto& file : signatures) {
    auto path = normalize_path(file.path);
    add_unique(impl_->dirty, path);
    add_unique(impl_->signed_order, path);
    impl_->signed_files[path] = file.digest;
  }
}

SnapshotBackup snapshot_and_backup(const std::vector<HmrUnit>& units,
                                   HmrStates& states) {
  SnapshotBackup backup{{}, states};
  for (const auto& unit : units) {
    auto state = states.contains(unit.id) ? states.at(unit.id) : nullptr;
    backup.snapshot[unit.id] = {state, state ? state->revision + 1 : 1};
  }
  return backup;
}

void SnapshotBackup::restore(const HmrPaths& ids) const {
  for (auto& id : ids) {
    if (!snapshot.contains(id)) continue;
    const auto& previous = snapshot.at(id).state;
    if (previous)
      states[id] = previous;
    else
      states.erase(id);
  }
}

HmrQueue& HmrQueue::shared() {
  static HmrQueue queue;
  return queue;
}

void HmrQueue::enter() {
  std::unique_lock lock(mutex_);
  if (owner_ == std::this_thread::get_id())
    throw std::logic_error("HMR_NESTED");
  auto ticket = issued_++;
  cv_.wait(lock, [&] { return completed_ == ticket; });
  owner_ = std::this_thread::get_id();
}

void HmrQueue::leave() {
  std::lock_guard lock(mutex_);
  owner_ = {};
  ++completed_;
  cv_.notify_all();
}

void HmrQueue::ready() {
  std::unique_lock lock(mutex_);
  auto barrier = issued_;
  cv_.wait(lock, [&] { return completed_ >= barrier; });
}

const std::string& HmrController::root() const { return impl_->options.root; }

HmrResult HmrController::flush() {
  if (closed()) throw std::logic_error("HMR_CLOSED");
  return impl_->queue.run([&] {
    std::lock_guard lock(impl_->state_mu);
    return impl_->transaction();
  });
}

void HmrController::ready() const { impl_->queue.ready(); }

void HmrController::close() {
  {
    std::lock_guard lock(impl_->mu);
    if (impl_->closed) return;
    impl_->closed = true;
    impl_->cv.notify_all();
  }
  impl_->watcher.stop();
}

bool HmrController::closed() const {
  std::lock_guard lock(impl_->mu);
  return impl_->closed;
}

ImportGraph HmrController::graph() const {
  std::lock_guard lock(impl_->state_mu);
  return impl_->graph;
}

GraphAnalysis HmrController::analysis() const {
  std::lock_guard lock(impl_->state_mu);
  return impl_->analysis;
}

HmrSnapshot HmrController::state_of(const std::string& id) const {
  std::lock_guard lock(impl_->state_mu);
  return impl_->state(id);
}

std::uint64_t HmrController::revision_of(const std::string& id) const {
  auto state = state_of(id);
  return state ? state->revision : 0;
}

HmrPaths HmrController::failed() const {
  std::lock_guard lock(impl_->state_mu);
  return {impl_->failed.begin(), impl_->failed.end()};
}

HmrResult HmrController::Impl::transaction() {
  graph = build_import_graph(entries, options.read_file);
  HmrPaths paths, ordered;
  HmrSignatures signatures, expected;
  {
    std::lock_guard lock(mu);
    paths.swap(dirty);
    expected.swap(signed_files);
    ordered.swap(signed_order);
  }
  auto signature = [&](const std::string& path) {
    if (!signatures.contains(path))
      signatures[path] = digest_text(options.read_file(path).value_or(path));
    return signatures.at(path);
  };
  HmrResult result;
  std::set<std::string> tampered;
  for (auto& path : ordered) {
    if (signature(path) == expected.at(path)) continue;
    for (auto& unit : options.units) {
      if (!matches(unit.entry, path)) continue;
      if (tampered.insert(unit.id).second) {
        retain(unit, paths);
        result.detail.aborted.push_back(
            {unit.id, "signature-mismatch",
             std::make_exception_ptr(
                 std::runtime_error("SIGNATURE_MISMATCH: " + path))});
      }
      break;
    }
  }
  bool fresh = !paths.empty();
  if (!fresh)
    for (auto& [id, roots] : retained)
      for (auto& root : roots) add_unique(paths, root);
  if (paths.empty()) return result;
  analysis = analyze_graph(graph, paths, entries, accepts);
  std::map<std::string, std::size_t> partitions;
  for (std::size_t i = 0; i < analysis.partitions.size(); ++i) {
    for (auto& entry : analysis.partitions[i]) partitions[entry] = i;
  }
  auto changed = [&](const std::string& file) {
    return std::ranges::any_of(paths,
                               [&](auto& path) { return matches(file, path); });
  };
  std::vector<Target> targets;
  for (auto& unit : options.units) {
    if (tampered.contains(unit.id)) continue;
    auto files = closure_of(graph, unit.entry);
    bool kept = retained.contains(unit.id);
    bool stale =
        fresh ? std::ranges::any_of(files, changed) ||
                    (kept && std::ranges::any_of(retained.at(unit.id), changed))
              : kept;
    if (!stale) continue;
    for (auto& file : files) signature(file);
    auto digest = closure_digest(graph, unit.entry, signatures);
    auto previous = state(unit.id);
    bool retry = failed.contains(unit.id);
    if (!retry && previous && previous->status == HmrStatus::Active &&
        previous->digest == digest) {
      result.reused.push_back(unit.id);
      result.detail.reused.push_back({unit.id, {}, {}});
      continue;
    }
    auto entry = normalize_path(unit.entry);
    auto group = partitions.contains(entry)
                     ? partitions.at(entry)
                     : analysis.partitions.size() + targets.size();
    targets.push_back({unit, group, retry, digest, previous, {}});
  }
  failed.insert(tampered.begin(), tampered.end());
  commit(targets, paths, result);
  for (auto& detail : result.detail.aborted)
    add_unique(result.aborted, detail.id);
  return result;
}

void HmrController::Impl::commit(std::vector<Target>& targets,
                                 const HmrPaths& paths, HmrResult& result) {
  std::vector<HmrUnit> units;
  for (auto& target : targets) units.push_back(target.unit);
  auto backup = snapshot_and_backup(units, states);
  std::set<std::size_t> blocked;
  auto abort = [&](const std::string& id, std::exception_ptr error) {
    if (std::ranges::find(result.aborted, id) != result.aborted.end()) return;
    result.aborted.push_back(id);
    result.detail.aborted.push_back({id, {}, error});
  };
  auto rollback = [&](const Target& origin) {
    blocked.insert(origin.partition);
    for (auto& item : targets) {
      if (item.partition == origin.partition &&
          item.unit.id != origin.unit.id) {
        abort(item.unit.id, std::make_exception_ptr(std::runtime_error(
                                "PARTITION_ROLLBACK: group:" +
                                std::to_string(item.partition))));
      }
    }
  };
  for (auto& target : targets) {
    auto& unit = target.unit;
    auto reason = options.classify ? options.classify(unit, paths) : "";
    if (!reason.empty()) {
      result.skipped.push_back(unit.id);
      result.detail.skipped.push_back({unit.id, reason, {}});
      continue;
    }
    auto version = backup.snapshot.at(unit.id).revision;
    try {
      auto artifact = options.build(unit, version, target.digest);
      auto instance = options.evaluate(artifact);
      target.candidate =
          std::make_shared<HmrState>(HmrState{unit,
                                              version,
                                              target.digest,
                                              std::move(artifact),
                                              instance,
                                              HmrStatus::Active,
                                              {}});
    } catch (...) {
      abort(unit.id, std::current_exception());
      rollback(target);
      retain(unit, paths);
    }
  }
  failed.insert(result.aborted.begin(), result.aborted.end());
  for (auto& id : result.skipped) {
    failed.erase(id);
    retained.erase(id);
  }
  std::vector<Target*> settled;
  auto compensate = [&](Target& target) {
    if (!options.compensate) return;
    try {
      options.compensate(target.unit, target.previous);
    } catch (...) { /* Continue restoring the other participants. */
    }
  };
  for (auto& target : targets) {
    if (!target.candidate || blocked.contains(target.partition)) continue;
    const auto& unit = target.unit;
    auto& candidate = *target.candidate;
    bool critical =
        std::ranges::find(options.critical, unit.id) != options.critical.end();
    try {
      std::function<void()> replace =
          [registry = options.registry, current = options.component_of,
           next = options.replacement_of, unit, instance = candidate.instance] {
            if (registry && current && next)
              registry->replace(current(unit), next(unit, instance));
          };
      if (critical && options.shadow_apply)
        options.shadow_apply(unit, candidate.instance);
      replace();
      options.apply(unit, candidate.instance, replace);
      states[unit.id] = target.candidate;
      failed.erase(unit.id);
      retained.erase(unit.id);
      settled.push_back(&target);
    } catch (...) {
      for (auto it = settled.rbegin(); it != settled.rend(); ++it) {
        auto& applied = **it;
        if (applied.partition != target.partition) continue;
        compensate(applied);
        backup.restore({applied.unit.id});
      }
      std::erase_if(settled, [&](auto item) {
        return item->partition == target.partition;
      });
      if (critical) compensate(target);
      candidate.status = HmrStatus::Failed;
      candidate.error = std::current_exception();
      states[unit.id] = target.candidate;
      failed.insert(unit.id);
      retain(unit, paths);
      rollback(target);
    }
  }
  for (auto item : settled) {
    result.settled.push_back(item->unit.id);
    result.detail.settled.push_back({item->unit.id, {}, {}});
    if (item->retry) result.retried.push_back(item->unit.id);
  }
}

}  // namespace zeta::framework
