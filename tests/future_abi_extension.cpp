#include <cstdint>
#include "zeta/framework/extension_abi.h"

// Plugin from the future: ABI newer than the host must be rejected
// before init.
extern "C" {

ZETA_EXTENSION_API std::uint32_t zeta_ext_abi_version(void) { return 99; }

ZETA_EXTENSION_API const char* zeta_ext_id(void) { return "ext.future"; }

ZETA_EXTENSION_API int zeta_ext_init(const zeta_host_services* host) {
  if (host == nullptr || host->register_contribution == nullptr) return -1;
  char error_buffer[128] = {};
  return host->register_contribution(host->ctx, "service", "future.must-not-run",
                                     "{\"interface\":\"future.must-not-run\"}",
                                     error_buffer, sizeof(error_buffer));
}

ZETA_EXTENSION_API int zeta_ext_shutdown(void) { return 0; }

}  // extern "C"