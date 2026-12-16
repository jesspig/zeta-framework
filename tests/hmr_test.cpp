#include "zeta/framework/hmr.hpp"

#include <future>

#include "test_framework.hpp"

using namespace zeta::framework;

int main() {
  ComponentRegistry registry;
  auto a = std::make_shared<int>(1), b = std::make_shared<int>(2);
  auto first = registry.add(a, {"stable", "root", a, b});
  CHECK(first->revision == 0);
  int events = 0;
  auto stop = registry.watch([&](auto node, auto previous) {
    CHECK(previous == first && node == registry.by_uid("stable"));
    ++events;
  });
  auto next = registry.replace(a, b);
  CHECK(next->revision == 1 && next->identity.parent == "root");
  CHECK(next->identity.config == a && next->identity.realm == b);
  CHECK(!registry.get(a) && registry.get(b) == next);
  stop();
  stop();
  CHECK(registry.replace(b, a)->revision == 2);
  CHECK(events == 1 && registry.size() == 1);
  try {
    registry.add(b, {"stable"});
    CHECK(false);
  } catch (const std::exception& e) {
    CHECK_EQ(std::string(e.what()), "DUPLICATE_COMPONENT_UID");
  }
  std::uint64_t generation = 1;
  PluginTransaction tx([&] { return generation; });
  std::string trace;
  auto item = [&](std::string name, int order) {
    return StagedPlugin{name,
                        [&, name] {
                          trace += name;
                          return [&, name] { trace += "-" + name; };
                        },
                        order};
  };
  tx.stage({item("old", 0)});
  ++generation;
  tx.stage({item("b", 20), item("a", 10), item("c", 20)});
  CHECK(tx.validate().empty());
  auto result = tx.commit(
      [](auto& record) {
        if (record.entry.name == "c") throw std::runtime_error("apply");
      },
      [&](auto& record) { trace += "~" + record.entry.name; });
  CHECK(result.error && result.installed.empty() && result.generation == 2);
  CHECK(result.stale.size() == 1 && result.stale.front().name == "old");
  CHECK(result.rolled_back.size() == 3 && tx.staged().empty());
  CHECK_EQ(trace, "abc~c-c~b-b~a-a");
  tx.stage({StagedPlugin{}});
  CHECK_EQ(tx.validate().size(), std::size_t{2});
  tx.discard();
  CHECK(tx.staged().empty());
  std::map<std::string, ComponentHandle> slots{{"key", a}};
  auto remove = identity_disposer(slots, "key", a);
  slots["key"] = b;
  remove();
  CHECK(slots.at("key") == b);
  slots["key"] = a;
  remove();
  CHECK(slots.contains("key"));
  std::map<std::string, std::string> files{
      {"a.ts", "import './shared';"},
      {"b.ts", "export {b} from './shared';"},
      {"shared.ts", "import('./leaf')"},
      {"leaf/index.ts", "value"},
      {"c.ts", "v1"}};
  auto read = [&](const std::string& path) -> std::optional<std::string> {
    if (files.contains(path)) return files.at(path);
    return {};
  };
  HmrPaths entries{"a.ts", "b.ts", "c.ts"};
  auto graph = build_import_graph(entries, read);
  auto analysis = analyze_graph(graph, {"leaf/index.ts"}, entries, entries);
  CHECK((analysis.partitions == std::vector<HmrPaths>{{"a.ts", "b.ts"}}));
  CHECK((analysis.accepted == HmrPaths{"a.ts", "b.ts"}));
  CHECK_EQ(closure_of(graph, "a.ts").size(), std::size_t{3});
  CHECK_EQ(normalize_path("./a\\../b"), "b");
  CHECK_EQ(sign_file("c.ts", read).digest, digest_text("v1"));
  auto before = closure_digest(graph, "a.ts", {});
  CHECK(before != closure_digest(graph, "a.ts", {{"shared.ts", "changed"}}));
  files["leaf/index.ts"] = "import '../a';";
  CHECK(!detect_cycles(build_import_graph(entries, read)).empty());
  files["leaf/index.ts"] = "value";
  HmrOptions options;
  options.units = {{"a", "a.ts"}, {"b", "b.ts"}, {"c", "c.ts"}};
  options.read_file = read;
  options.critical = {"b"};
  bool fail_build = false, fail_apply = false, skip = false;
  options.build = [&](auto& unit, auto version, auto& digest) {
    if (fail_build && unit.id == "b") throw std::runtime_error("build");
    return BuildArtifact{unit.id, digest, version};
  };
  options.evaluate = [](auto& artifact) {
    return std::make_shared<int>(artifact.version);
  };
  options.classify = [&](auto& unit, auto&) {
    return skip && unit.id == "c" ? "native-addon" : "";
  };
  options.shadow_apply = [&](auto& unit, auto&) { trace += "?" + unit.id; };
  options.apply = [&](auto& unit, auto&, auto&) {
    trace += unit.id;
    if (fail_apply && unit.id == "b") throw std::runtime_error("apply");
  };
  options.compensate = [&](auto& unit, auto previous) {
    CHECK(previous && previous->revision == 1);
    trace += "-" + unit.id;
  };
  HmrController ctrl(options);
  ctrl.mark_dirty({"shared.ts"});
  trace.clear();
  CHECK((ctrl.flush().settled == HmrPaths{"a", "b"}));
  CHECK_EQ(trace, "a?bb");
  auto old = ctrl.state_of("a");
  ctrl.mark_dirty({"shared.ts"});
  CHECK((ctrl.flush().reused == HmrPaths{"a", "b"}));
  files["shared.ts"] = "v2";
  fail_build = true;
  ctrl.mark_dirty({"shared.ts", "c.ts"});
  auto aborted = ctrl.flush();
  CHECK_EQ(aborted.aborted.size(), std::size_t{2});
  CHECK(aborted.settled == HmrPaths{"c"});
  CHECK(ctrl.state_of("a") == old && ctrl.revision_of("b") == 1);
  CHECK(!ctrl.graph().edges.at("shared.ts").size());
  fail_build = false;
  fail_apply = true;
  trace.clear();
  ctrl.mark_dirty({"shared.ts"});
  auto failed = ctrl.flush();
  CHECK(failed.settled.empty() && ctrl.state_of("a") == old);
  CHECK(ctrl.state_of("b")->status == HmrStatus::Failed);
  CHECK_EQ(trace, "a?bb-a-b");
  fail_apply = false;
  ctrl.mark_dirty({"c.ts"});
  CHECK(ctrl.flush().retried.empty());
  ctrl.mark_dirty({"shared.ts"});
  CHECK(ctrl.flush().retried == HmrPaths{"b"});
  CHECK_EQ(ctrl.revision_of("b"), 3u);
  ctrl.mark_dirty_signed({{"c.ts", "tampered"}});
  CHECK(ctrl.flush().aborted == HmrPaths{"c"});
  CHECK_EQ(ctrl.revision_of("c"), 1u);
  skip = true;
  CHECK(ctrl.flush().skipped == HmrPaths{"c"});
  CHECK(ctrl.failed().empty());
  ctrl.close();
  try {
    ctrl.flush();
    CHECK(false);
  } catch (const std::exception& e) {
    CHECK_EQ(std::string(e.what()), "HMR_CLOSED");
  }
  auto live = std::make_shared<ComponentRegistry>();
  live->add(a, {"active"});
  options.units = {{"a", "a.ts"}};
  options.registry = live;
  options.component_of = [&](auto&) { return a; };
  options.replacement_of = [&](auto&, auto&) { return b; };
  std::promise<void> entered, release;
  HmrController* running = nullptr;
  options.apply = [&](auto&, auto&, auto&) {
    try {
      running->flush();
      CHECK(false);
    } catch (const std::exception& e) {
      CHECK_EQ(std::string(e.what()), "HMR_NESTED");
    }
    entered.set_value();
    release.get_future().wait();
  };
  HmrController queue(options);
  running = &queue;
  queue.mark_dirty({"a.ts"});
  auto pending = std::async(std::launch::async, [&] { return queue.flush(); });
  entered.get_future().wait();
  queue.close();
  queue.notify_file("a.ts");
  release.set_value();
  queue.ready();
  CHECK(queue.closed() && queue.state_of("a"));
  CHECK(pending.get().settled == HmrPaths{"a"});
  CHECK(live->by_uid("active")->component == b && live->revision_of(b) == 1);
  HmrStates states{{"a", old}};
  auto backup =
      snapshot_and_backup({{"a", "a.ts"}, {"missing", "m.ts"}}, states);
  CHECK_EQ(backup.snapshot.at("a").revision, 2u);
  states.erase("a");
  states["missing"] = old;
  backup.restore({"a", "missing", "unrelated"});
  CHECK(states.at("a") == old && !states.contains("missing"));
  HmrQueue isolated;
  CHECK(run_exclusive([&] { return isolated.run([] { return 42; }); }) == 42);
  try {
    run_exclusive([] { run_exclusive([] {}); });
    CHECK(false);
  } catch (const std::logic_error& e) {
    CHECK_EQ(std::string(e.what()), "HMR_NESTED");
  }
  isolated.ready();
  CHECK_EQ(ctrl.root(), options.root);
  CHECK_EQ(ctrl.strategy(), "closure-digest-connected-unit");
  HmrOptions signed_options;
  signed_options.read_file = read;
  signed_options.units = {{"a", "a.ts"}, {"c", "c.ts"}};
  HmrController signed_ctrl(signed_options);
  signed_ctrl.mark_dirty_signed({{"c.ts", "wrong"}, {"a.ts", "wrong"}});
  CHECK((signed_ctrl.flush().aborted == HmrPaths{"c", "a"}));
  auto binary = [](const std::string&) -> std::optional<HmrFile> {
    std::string text = "import './unexpected';";
    return HmrBytes(text.begin(), text.end());
  };
  CHECK(build_import_graph({"binary"}, binary).edges.at("binary").empty());
  CHECK_EQ(sign_file("binary", binary).digest,
           digest_text("import './unexpected';"));
  return zftest::finish();
}
