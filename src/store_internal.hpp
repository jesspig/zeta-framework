#pragma once

// Internal factory shared by store.cpp and store_sqlite.cpp.

#include <memory>
#include <optional>

#include "zeta/framework/store.hpp"

namespace zeta::framework::detail {

std::unique_ptr<IStore> make_sqlite_store(const StoreOptions& options,
                                          std::optional<StoreError>* error);

}  // namespace zeta::framework::detail

namespace zeta::framework::objects::detail {

class Backend {
 public:
  virtual ~Backend() = default;
  virtual void install(const std::string&, Value) = 0;
  virtual CommitWriteView row(const std::string&) const = 0;
  virtual void publish(const Writes&, const StoreFaults&) = 0;
  virtual void close() {}
};

}  // namespace zeta::framework::objects::detail
