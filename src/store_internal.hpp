#pragma once

// Internal factory shared by store.cpp and store_sqlite.cpp.

#include <memory>
#include <optional>

#include "zeta/framework/store.hpp"

namespace zeta::framework::detail {

std::unique_ptr<IStore> make_sqlite_store(const StoreOptions& options,
                                          std::optional<StoreError>* error);

}  // namespace zeta::framework::detail
