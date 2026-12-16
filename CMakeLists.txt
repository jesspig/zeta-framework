cmake_minimum_required(VERSION 3.24)
project(zeta-framework VERSION 0.1.0 LANGUAGES C CXX)

include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Contract fingerprints depend on UTF-8 bytes regardless of the host code page.
if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
endif()

option(ZETA_FRAMEWORK_BUILD_TESTS "Build zeta-framework tests" ON)
option(ZETA_FRAMEWORK_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

if(ZETA_FRAMEWORK_SANITIZERS)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
  set(ZETA_RUNTIME_SANITIZERS ON CACHE BOOL "" FORCE)
endif()

# Upstream runtime is consumed from the pinned submodule source tree.
# Its own tests must not be built here: BUILD_TESTING is lowered for the
# duration of add_subdirectory and restored afterwards.
set(_zeta_framework_saved_testing ${BUILD_TESTING})
set(BUILD_TESTING OFF)
add_subdirectory(libs/zeta-runtime)
set(BUILD_TESTING ${_zeta_framework_saved_testing})

# SQLite: pinned submodule mirroring the official release package. This
# project compiles sqlite3.c itself; the mirror's own CMakeLists.txt is
# deliberately not used. Lock values live in scripts/sqlite-lock.json and
# are enforced by scripts/audit-sqlite-lock.cmake (also a ctest case).
add_library(zeta_framework_sqlite3 STATIC libs/sqlite/sqlite3.c)
target_include_directories(zeta_framework_sqlite3 PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/libs/sqlite>)
target_compile_definitions(zeta_framework_sqlite3 PRIVATE
  SQLITE_THREADSAFE=1
  SQLITE_ENABLE_MATH_FUNCTIONS=1
  SQLITE_DEFAULT_MEMSTATUS=0
  SQLITE_OMIT_DEPRECATED=1)
set_target_properties(zeta_framework_sqlite3 PROPERTIES
  C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON OUTPUT_NAME zeta_framework_sqlite3)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" OR CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(zeta_framework_sqlite3 PRIVATE -Wno-everything)
endif()

add_library(zeta_framework
  src/objects.cpp
  src/object_jobs.cpp
  src/object_rollout.cpp
  src/object_transport.cpp
  src/object_link.cpp
  src/object_host.cpp
  src/sha256.cpp
  src/store.cpp
  src/store_sqlite.cpp
  src/manifest.cpp
  src/watcher.cpp
  src/hmr.cpp
  src/hmr_graph.cpp
  src/hmr_controller.cpp
  src/contribution.cpp
  src/sdk.cpp
  src/loader.cpp
  src/dynamic_library.cpp
  src/reconcile.cpp
  src/observability.cpp
  src/telemetry_spool.cpp
  src/telemetry_pipeline.cpp
  src/span_collector.cpp
  src/otlp.cpp
  src/events.cpp
  src/context.cpp
  src/assertions.cpp
  src/service_plugin.cpp
  src/extension_policy.cpp
  src/digest.cpp
  src/resources.cpp
  src/host.cpp
  src/process.cpp
)
add_library(zeta_framework::zeta_framework ALIAS zeta_framework)
target_include_directories(zeta_framework PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_features(zeta_framework PUBLIC cxx_std_20)
set_target_properties(zeta_framework PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON OUTPUT_NAME zeta_framework)
target_link_libraries(zeta_framework PUBLIC zeta_runtime PRIVATE zeta_framework_sqlite3 $<BUILD_INTERFACE:${CMAKE_DL_LIBS}>)
if(WIN32)
  target_link_libraries(zeta_framework PRIVATE ws2_32)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(zeta_framework PRIVATE -Wall -Wextra -Wpedantic)
elseif(MSVC)
  target_compile_options(zeta_framework PRIVATE /W4)
endif()

# SDK interface consumed by extension authors (zeta_add_extension).
add_library(zeta_framework_sdk INTERFACE)
add_library(zeta_framework::zeta_framework_sdk ALIAS zeta_framework_sdk)
target_include_directories(zeta_framework_sdk INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_features(zeta_framework_sdk INTERFACE cxx_std_20)
target_link_libraries(zeta_framework_sdk INTERFACE zeta_framework)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ZetaFrameworkExtension.cmake)

install(TARGETS zeta_framework zeta_framework_sdk zeta_framework_sqlite3
  EXPORT zeta-framework-targets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT zeta-framework-targets FILE zeta-framework-targets.cmake
  NAMESPACE zeta_framework::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-framework)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ZetaFrameworkExtension.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-framework)
configure_package_config_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/zeta-framework-config.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/zeta-framework-config.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-framework)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/zeta-framework-config.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-framework)

if(ZETA_FRAMEWORK_BUILD_TESTS AND BUILD_TESTING)
  add_subdirectory(tests)
endif()

add_test(NAME sqlite_lock_audit COMMAND ${CMAKE_COMMAND}
  -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
  -DLOCK_FILE=${CMAKE_CURRENT_SOURCE_DIR}/scripts/sqlite-lock.json
  -P ${CMAKE_CURRENT_SOURCE_DIR}/scripts/audit-sqlite-lock.cmake)
set_tests_properties(sqlite_lock_audit PROPERTIES TIMEOUT 300)