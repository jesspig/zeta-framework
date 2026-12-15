# zeta_add_extension(<target> SOURCES <src>... ABI_VERSION <n> [INIT_LEVEL <0-3>] [OUTPUT_NAME <name>])
# ABI_VERSION is required with no default (explicit pinning). The version
# and init level are baked in as compile definitions for the SDK entry points.
include_guard(GLOBAL)

function(zeta_add_extension target)
  cmake_parse_arguments(ZAE "" "ABI_VERSION;INIT_LEVEL;OUTPUT_NAME" "SOURCES" ${ARGN})
  if(NOT DEFINED ZAE_ABI_VERSION OR ZAE_ABI_VERSION STREQUAL "")
    message(FATAL_ERROR "zeta_add_extension(${target}): ABI_VERSION is required (no default; pin it explicitly)")
  endif()
  if(NOT ZAE_SOURCES)
    message(FATAL_ERROR "zeta_add_extension(${target}): SOURCES is required")
  endif()
  if(NOT DEFINED ZAE_INIT_LEVEL OR ZAE_INIT_LEVEL STREQUAL "")
    set(ZAE_INIT_LEVEL 0)
  endif()
  add_library(${target} MODULE ${ZAE_SOURCES})
  target_link_libraries(${target} PRIVATE zeta_framework::zeta_framework_sdk)
  target_compile_definitions(${target} PRIVATE
    ZETA_EXTENSION_BUILDING=1
    ZETA_EXTENSION_ABI_VERSION=${ZAE_ABI_VERSION}
    ZETA_EXTENSION_INIT_LEVEL=${ZAE_INIT_LEVEL})
  if(ZAE_OUTPUT_NAME)
    set_target_properties(${target} PROPERTIES OUTPUT_NAME ${ZAE_OUTPUT_NAME})
  endif()
  if(WIN32)
    set_target_properties(${target} PROPERTIES SUFFIX ".dll")
  elseif(APPLE)
    set_target_properties(${target} PROPERTIES SUFFIX ".so")
  endif()
endfunction()
