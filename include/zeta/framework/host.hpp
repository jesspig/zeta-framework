#pragma once

// Framework host composition (IF-01..IF-05): owns the runtime kernel,
// the extension loader, the reconciler, the resource registry and the
// observability facade, wired together. Downstream code consumes this
// object (or the individual module interfaces) and never reaches into
// module internals.

#include <string>
#include <vector>

#include "zeta/framework/context.hpp"
#include "zeta/framework/loader.hpp"
#include "zeta/framework/observability.hpp"
#include "zeta/framework/process.hpp"
#include "zeta/framework/reconcile.hpp"
#include "zeta/framework/resources.hpp"
#include "zeta/framework/store.hpp"
#include "zeta/runtime/fiber.hpp"

namespace zeta::framework {

class FrameworkHost {
 public:
  explicit FrameworkHost(std::vector<std::string> host_tags);
  ~FrameworkHost();

  runtime::Runtime& runtime() { return runtime_; }
  ExtensionLoader& loader() { return loader_; }
  const ExtensionLoader& loader() const { return loader_; }
  ContributionRegistry& contributions() { return loader_.contributions(); }
  ResourceRegistry& resources() { return resources_; }
  Observability& observability() { return observability_; }
  Reconciler& reconciler() { return reconciler_; }
  ProcessSupervisor& process_supervisor() { return process_supervisor_; }

  struct TrackedRecord {
    std::string track;
    std::string id;
    LoadState state = LoadState::Discovered;
    std::string detail;
  };
  // Unified view over the in-process loader registry and the
  // out-of-process supervisor registry (F-07 alignment surface:
  // one query, explicitly labelled tracks).
  std::vector<TrackedRecord> tracked_records() const;

  Context make_context(std::string realm);

  OpenStoreResult open_document_store(const StoreOptions& options) {
    return open_store(options);
  }

 private:
  runtime::Runtime runtime_;
  ResourceRegistry resources_;
  Observability observability_;
  ExtensionLoader loader_;
  ProcessSupervisor process_supervisor_;
  Reconciler reconciler_;
};

}  // namespace zeta::framework