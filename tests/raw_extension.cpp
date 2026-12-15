#include <cstdint>
#include <cstring>

#include "zeta/framework/extension_abi.h"

// Raw C ABI plugin exercising the deprecated symbol alias and the
// producer-allocates/frees payload rule. Intentionally exports only
// the deprecated zeta_ext_version name.
extern "C" {

ZETA_EXTENSION_API std::uint32_t zeta_ext_version(void) { return 1; }

ZETA_EXTENSION_API const char* zeta_ext_id(void) { return "ext.raw"; }

ZETA_EXTENSION_API int zeta_ext_init(const zeta_host_services* host) {
  if (host == nullptr || host->register_contribution == nullptr) return -1;
  if (host->log != nullptr) host->log(host->ctx, 2, "ext.raw", "raw init");
  const char* payload = "{\"interface\":\"raw.echo\"}";
  const char* text = payload;
  char* copy = nullptr;
  if (host->alloc != nullptr) {
    const std::size_t size = std::strlen(payload) + 1;
    copy = static_cast<char*>(host->alloc(host->ctx, size));
    if (copy != nullptr) {
      std::memcpy(copy, payload, size);
      text = copy;
    }
  }
  char error_buffer[128] = {};
  const int rc = host->register_contribution(host->ctx, "service", "raw.echo",
                                             text, error_buffer,
                                             sizeof(error_buffer));
  if (copy != nullptr && host->free_memory != nullptr) {
    host->free_memory(host->ctx, copy);
  }
  return rc == 0 ? 0 : rc;
}

ZETA_EXTENSION_API int zeta_ext_shutdown(void) { return 0; }

}  // extern "C"