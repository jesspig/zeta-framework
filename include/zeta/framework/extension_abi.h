#pragma once

/* Extension C ABI (IF-03). Pure C surface: the host resolves plugin
 * entry points by name from the loaded library, negotiates the ABI
 * version, and passes a host-services table into init. No exception
 * crosses this boundary in either direction; failures are integer
 * codes plus an optional error buffer.
 *
 * Symbol names are stable forever (C-02): once published, a name is
 * only deprecated with an alias kept working, never removed.
 *
 *   uint32_t    zeta_ext_abi_version(void)          current name
 *   uint32_t    zeta_ext_version(void)              DEPRECATED alias of
 *                                                   zeta_ext_abi_version
 *   const char* zeta_ext_id(void)
 *   uint32_t    zeta_ext_required_init_level(void)  optional; absent = 0
 *   int         zeta_ext_init(const zeta_host_services*)
 *   int         zeta_ext_shutdown(void)
 *
 * Memory rule: the producer allocates. Strings returned by entry
 * points must stay valid until shutdown. Payloads handed to
 * register_contribution are copied by the host synchronously during
 * the callback, so the plugin may free them as soon as the callback
 * returns; plugins that allocate payload text should use the host
 * alloc/free pair from zeta_host_services.
 */

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Host-supported extension ABI version (this build supports exactly 1). */
#define ZETA_HOST_EXTENSION_ABI_VERSION 1u

/* Plugin-pinned ABI version; build systems set this for SDK plugins. */
#ifndef ZETA_EXTENSION_ABI_VERSION
#define ZETA_EXTENSION_ABI_VERSION ZETA_HOST_EXTENSION_ABI_VERSION
#endif

/* Plugin-required host init level; 0 = bootstrap. Build systems set
 * this for SDK plugins. See zeta/framework/contribution.hpp for the
 * C++ InitLevel mirror. */
#ifndef ZETA_EXTENSION_INIT_LEVEL
#define ZETA_EXTENSION_INIT_LEVEL 0u
#endif

#define ZETA_INIT_LEVEL_BOOTSTRAP 0u
#define ZETA_INIT_LEVEL_CORE 1u
#define ZETA_INIT_LEVEL_READY 2u
#define ZETA_INIT_LEVEL_FULL 3u

/* The six contribution kinds, as wire names. */
#define ZETA_CONTRIBUTION_COEFFECT "coeffect"
#define ZETA_CONTRIBUTION_FIBER "fiber"
#define ZETA_CONTRIBUTION_SERVICE "service"
#define ZETA_CONTRIBUTION_RESOURCE "resource"
#define ZETA_CONTRIBUTION_COMMAND "command"
#define ZETA_CONTRIBUTION_OBSERVER "observer"

#if defined(_WIN32)
#if defined(ZETA_EXTENSION_BUILDING)
#define ZETA_EXTENSION_API __declspec(dllexport)
#else
#define ZETA_EXTENSION_API
#endif
#else
#define ZETA_EXTENSION_API __attribute__((visibility("default")))
#endif

typedef struct zeta_host_services zeta_host_services;

/* Returns 0 when the contribution was accepted, -1 when this single
 * item was rejected (error_buffer receives a short reason). Other
 * contributions are unaffected by one rejection (E-REG-01). */
typedef int (*zeta_register_contribution_fn)(void* ctx, const char* kind,
                                             const char* name,
                                             const char* payload_json,
                                             char* error_buffer,
                                             size_t error_capacity);

/* level: 0 trace, 1 debug, 2 info, 3 warn, 4 error. */
typedef void (*zeta_host_log_fn)(void* ctx, int level, const char* category,
                                 const char* message);

typedef void* (*zeta_host_alloc_fn)(void* ctx, size_t size);
typedef void (*zeta_host_free_fn)(void* ctx, void* ptr);

struct zeta_host_services {
  uint32_t abi_version;
  uint32_t host_init_level;
  void* ctx;
  zeta_register_contribution_fn register_contribution;
  zeta_host_log_fn log;
  zeta_host_alloc_fn alloc;
  zeta_host_free_fn free_memory;
};

#if defined(__cplusplus)
} /* extern "C" */
#endif
