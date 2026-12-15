#pragma once

// Extension SDK (IF-03 author side): a generator object
// (ExtensionBuilder), a registration macro (ZETA_EXTENSION_ENTRY) and
// the zeta_add_extension CMake function. There is no code-generation
// step: the macro expands directly to the C ABI entry points.
//
// Author pattern:
//
//   zeta::framework::ExtensionBuilder& describe_example() {
//     static zeta::framework::ExtensionBuilder builder("ext.example");
//     builder.contribute(zeta::framework::ContributionKind::Service,
//                        "example.echo",
//                        zeta::framework::Value::object(
//                            {{"interface", zeta::framework::Value::string("example.echo")}}));
//     return builder;
//   }
//   ZETA_EXTENSION_ENTRY(describe_example)
//
// The builder is constructed once (describe runs a single time); the
// pinned ABI version and init level normally come from the
// zeta_add_extension compile definitions.

#include <cstdint>
#include <string>
#include <vector>

#include "zeta/framework/contribution.hpp"
#include "zeta/framework/extension_abi.h"

namespace zeta::framework {

struct ExtensionDescriptor {
  std::string id;
  std::uint32_t abi_version = ZETA_EXTENSION_ABI_VERSION;
  InitLevel init_level = InitLevel::Bootstrap;
  std::vector<Contribution> contributions;
};

class ExtensionBuilder {
 public:
  explicit ExtensionBuilder(std::string id) : id_(std::move(id)) {}

  ExtensionBuilder& abi_version(std::uint32_t version) {
    abi_version_ = version;
    return *this;
  }
  ExtensionBuilder& init_level(InitLevel level) {
    init_level_ = level;
    return *this;
  }
  ExtensionBuilder& contribute(ContributionKind kind, std::string name, Value payload);
  // Wire-name overload; throws std::invalid_argument on an unknown
  // kind because that is a plugin-author programming error.
  ExtensionBuilder& contribute(std::string kind_name, std::string name, Value payload);

  const std::string& id() const { return id_; }
  std::uint32_t abi_version() const { return abi_version_; }
  InitLevel init_level() const { return init_level_; }
  const std::vector<Contribution>& contributions() const { return contributions_; }
  ExtensionDescriptor descriptor() const {
    return ExtensionDescriptor{id_, abi_version_, init_level_, contributions_};
  }

 private:
  std::string id_;
  std::uint32_t abi_version_ = ZETA_EXTENSION_ABI_VERSION;
  InitLevel init_level_ = static_cast<InitLevel>(ZETA_EXTENSION_INIT_LEVEL);
  std::vector<Contribution> contributions_;
};

namespace detail {

// Runs describe exactly once and returns its builder thereafter.
ExtensionBuilder& builder_instance(ExtensionBuilder& (*describe)());
int extension_entry_init(const ExtensionBuilder& builder,
                         const zeta_host_services* host);
int extension_entry_shutdown();

}  // namespace detail
}  // namespace zeta::framework

#define ZETA_EXTENSION_ENTRY(describe_fn) \
  extern "C" { \
  ZETA_EXTENSION_API std::uint32_t zeta_ext_abi_version(void) { \
    return zeta::framework::detail::builder_instance(describe_fn).abi_version(); \
  } \
  ZETA_EXTENSION_API std::uint32_t zeta_ext_version(void) { \
    return zeta::framework::detail::builder_instance(describe_fn).abi_version(); \
  } \
  ZETA_EXTENSION_API const char* zeta_ext_id(void) { \
    return zeta::framework::detail::builder_instance(describe_fn).id().c_str(); \
  } \
  ZETA_EXTENSION_API std::uint32_t zeta_ext_required_init_level(void) { \
    return static_cast<std::uint32_t>( \
        zeta::framework::detail::builder_instance(describe_fn).init_level()); \
  } \
  ZETA_EXTENSION_API int zeta_ext_init(const zeta_host_services* host) { \
    return zeta::framework::detail::extension_entry_init( \
        zeta::framework::detail::builder_instance(describe_fn), host); \
  } \
  ZETA_EXTENSION_API int zeta_ext_shutdown(void) { \
    return zeta::framework::detail::extension_entry_shutdown(); \
  } \
  } \
