#pragma once

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace zeta::framework {

using ComponentHandle = std::shared_ptr<void>;
struct ComponentIdentity {
  std::optional<std::string> uid, parent;
  ComponentHandle config, realm;
};
struct ComponentNode {
  ComponentIdentity identity;
  ComponentHandle component;
  std::uint64_t revision = 0;
};

class ComponentRegistry {
 public:
  using Node = std::shared_ptr<const ComponentNode>;
  using Listener = std::function<void(Node, Node)>;
  explicit ComponentRegistry(std::function<std::string()> next_uid = {});
  Node add(ComponentHandle component, ComponentIdentity identity = {});
  Node replace(ComponentHandle component, ComponentHandle replacement);
  Node get(ComponentHandle component) const;
  Node by_uid(const std::string& uid) const;
  std::uint64_t revision_of(ComponentHandle component) const;
  std::size_t size() const { return nodes_.size(); }
  std::function<void()> watch(Listener listener);

 private:
  Node publish(Node node, Node previous);
  std::map<ComponentHandle, Node> nodes_;
  std::map<std::string, Node> index_;
  std::function<std::string()> next_uid_;
  using Listeners = std::map<std::uint64_t, Listener>;
  std::shared_ptr<Listeners> listeners_ = std::make_shared<Listeners>();
  std::uint64_t sequence_ = 0;
};

using PluginDisposer = std::function<void()>;
struct StagedPlugin {
  std::string name;
  std::function<PluginDisposer()> install;
  int order = 100;
  std::uint64_t generation = 0;
  ComponentHandle realm;
  bool replaceable = true, required = false, trusted = false;
  std::optional<std::string> source, digest;
  std::vector<std::string> capabilities;
};
struct PluginInstallRecord {
  StagedPlugin entry;
  PluginDisposer dispose;
};
struct PluginCommitResult {
  std::uint64_t generation = 0;
  std::vector<PluginInstallRecord> installed, rolled_back;
  std::vector<StagedPlugin> stale;
  std::exception_ptr error;
};

class PluginTransaction {
 public:
  using Handler = std::function<void(const PluginInstallRecord&)>;
  using Rule = std::function<std::optional<std::string>(const StagedPlugin&)>;
  using Installer = std::function<PluginDisposer(const StagedPlugin&)>;
  explicit PluginTransaction(std::function<std::uint64_t()> generation =
                                 [] { return 0; })
      : generation_(std::move(generation)) {}
  std::uint64_t generation() const { return generation_(); }
  std::vector<StagedPlugin> stage(std::vector<StagedPlugin> inputs);
  std::vector<StagedPlugin> staged() const { return staged_; }
  void discard() { staged_.clear(); }
  std::vector<std::pair<StagedPlugin, std::string>> validate(
      std::optional<std::vector<Rule>> rules = {}) const;
  PluginCommitResult commit(Handler apply, Handler unapply = {},
                            Installer install = {});

 private:
  std::function<std::uint64_t()> generation_;
  std::vector<StagedPlugin> staged_;
};

template <class Map>
PluginDisposer identity_disposer(Map& map, typename Map::key_type key,
                                 typename Map::mapped_type value) {
  return [&map, key, value, armed = std::make_shared<bool>(true)] {
    if (!std::exchange(*armed, false)) return;
    auto it = map.find(key);
    if (it != map.end() && it->second == value) map.erase(it);
  };
}

using HmrPaths = std::vector<std::string>;
using HmrBytes = std::vector<std::uint8_t>;
using HmrFile = std::variant<std::string, HmrBytes>;
using HmrReader = std::function<std::optional<HmrFile>(const std::string&)>;
using HmrSignatures = std::map<std::string, std::string>;
struct FileSignature {
  std::string path, digest;
};
struct ImportGraph {
  HmrPaths nodes;
  std::map<std::string, HmrPaths> edges;
};
struct GraphAnalysis {
  HmrPaths accepted, declined;
  std::vector<HmrPaths> partitions, cycles;
};

std::string digest_text(const HmrFile& input);
FileSignature sign_file(const std::string& path, const HmrReader& read);
std::string normalize_path(std::string path);
HmrPaths parse_imports(const std::string& source, const std::string& file);
ImportGraph build_import_graph(HmrPaths entries, const HmrReader& read);
std::vector<HmrPaths> detect_cycles(const ImportGraph& graph);
HmrPaths closure_of(const ImportGraph& graph, const std::string& entry);
std::string closure_digest(const ImportGraph& graph, const std::string& entry,
                           const HmrSignatures& signatures);
GraphAnalysis analyze_graph(const ImportGraph& graph, HmrPaths changed,
                            const HmrPaths& entries, const HmrPaths& accepts);

struct HmrUnit {
  std::string id, entry;
  HmrPaths accepts;
};
struct BuildArtifact {
  std::string id, digest;
  std::uint64_t version;
  std::optional<std::string> code;
};
enum class HmrStatus { Active, Failed };
struct HmrState {
  HmrUnit unit;
  std::uint64_t revision;
  std::string digest;
  BuildArtifact artifact;
  ComponentHandle instance;
  HmrStatus status = HmrStatus::Active;
  std::exception_ptr error;
};
using HmrSnapshot = std::shared_ptr<const HmrState>;
using HmrStates = std::map<std::string, HmrSnapshot>;
struct UnitSnapshot {
  HmrSnapshot state;
  std::uint64_t revision;
};
struct SnapshotBackup {
  std::map<std::string, UnitSnapshot> snapshot;
  HmrStates& states;
  void restore(const HmrPaths& ids) const;
};
SnapshotBackup snapshot_and_backup(const std::vector<HmrUnit>& units,
                                   HmrStates& states);

class HmrQueue {
 public:
  template <class F>
  decltype(auto) run(F&& fn) {
    enter();
    struct Completion {
      HmrQueue& queue;
      ~Completion() { queue.leave(); }
    } completion{*this};
    return std::invoke(std::forward<F>(fn));
  }
  void ready();
  static HmrQueue& shared();

 private:
  void enter();
  void leave();
  std::thread::id owner_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::uint64_t issued_ = 0, completed_ = 0;
};

template <class F>
decltype(auto) run_exclusive(F&& fn) {
  return HmrQueue::shared().run(std::forward<F>(fn));
}

struct HmrDetail {
  std::string id, reason;
  std::exception_ptr error;
};
struct HmrResult {
  HmrPaths settled, reused, aborted, skipped, retried;
  struct {
    std::vector<HmrDetail> settled, reused, aborted, skipped;
  } detail;
};
struct HmrOptions {
  std::string root;
  std::vector<HmrUnit> units;
  bool auto_watch = false;
  int debounce_ms = 100;
  std::function<void(std::exception_ptr)> on_error;
  HmrReader read_file;
  std::function<BuildArtifact(const HmrUnit&, std::uint64_t,
                              const std::string&)>
      build;
  std::function<ComponentHandle(const BuildArtifact&)> evaluate;
  std::function<void(const HmrUnit&, const ComponentHandle&,
                     const std::function<void()>&)>
      apply;
  std::function<std::string(const HmrUnit&, const HmrPaths&)> classify;
  HmrPaths critical;
  std::function<void(const HmrUnit&, const ComponentHandle&)> shadow_apply;
  std::function<void(const HmrUnit&, HmrSnapshot)> compensate;
  std::shared_ptr<ComponentRegistry> registry;
  std::function<ComponentHandle(const HmrUnit&)> component_of;
  std::function<ComponentHandle(const HmrUnit&, const ComponentHandle&)>
      replacement_of;
};

class HmrController {
 public:
  explicit HmrController(HmrOptions options);
  ~HmrController();
  const std::string& root() const;
  static constexpr std::string_view strategy() {
    return "closure-digest-connected-unit";
  }
  void mark_dirty(const HmrPaths& files);
  void mark_dirty_signed(const std::vector<FileSignature>& signatures);
  void notify_file(const std::string& path);
  std::vector<std::exception_ptr> errors() const;
  HmrResult flush();
  void ready() const;
  HmrSnapshot state_of(const std::string& id) const;
  std::uint64_t revision_of(const std::string& id) const;
  HmrPaths failed() const;
  ImportGraph graph() const;
  GraphAnalysis analysis() const;
  void close();
  bool closed() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace zeta::framework
