# Downstream smoke: install this project, then configure, build and
# run a consumer that uses find_package(zeta-framework) and
# zeta_add_extension. Mirrors the runtime repository smoke pattern.
if(NOT DEFINED SOURCE_DIR OR NOT DEFINED BUILD_DIR OR NOT DEFINED BUILD_ROOT OR NOT DEFINED GENERATOR)
  message(FATAL_ERROR "downstream_smoke requires SOURCE_DIR, BUILD_DIR, BUILD_ROOT, GENERATOR")
endif()
set(_install "${BUILD_ROOT}/install")
set(_project "${BUILD_ROOT}/project")
file(REMOVE_RECURSE "${BUILD_ROOT}")
file(MAKE_DIRECTORY "${BUILD_ROOT}")

# Config-aware selection: single-config generators pass BUILD_TYPE;
# multi-config generators leave BUILD_TYPE empty and default to Debug.
# Configure, build and install all use the same effective config, and
# --config is never passed empty.
set(_effective_config "${BUILD_TYPE}")
if(_effective_config STREQUAL "")
  set(_effective_config "Debug")
endif()

execute_process(COMMAND ${CMAKE_COMMAND} --install ${BUILD_DIR}
  --prefix "${_install}" --config ${_effective_config}
  RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _res EQUAL 0)
  message(FATAL_ERROR "install failed: ${_err} ${_out}")
endif()

set(_config_args
  -DCMAKE_PREFIX_PATH=${_install}
  -DCMAKE_BUILD_TYPE=${_effective_config})
if(DEFINED SANITIZERS)
  list(APPEND _config_args -DZETA_FRAMEWORK_SANITIZERS=${SANITIZERS})
endif()
if(DEFINED CXX_COMPILER AND NOT CXX_COMPILER STREQUAL "")
  list(APPEND _config_args -DCMAKE_CXX_COMPILER=${CXX_COMPILER})
endif()
execute_process(COMMAND ${CMAKE_COMMAND} -S ${SOURCE_DIR}/tests/downstream
  -B "${_project}" "-G${GENERATOR}" ${_config_args}
  RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _res EQUAL 0)
  message(FATAL_ERROR "downstream configure failed: ${_err} ${_out}")
endif()

execute_process(COMMAND ${CMAKE_COMMAND} --build "${_project}" --config ${_effective_config}
  RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _res EQUAL 0)
  message(FATAL_ERROR "downstream build failed: ${_err} ${_out}")
endif()

set(_exe_name "downstream_main")
if(WIN32)
  string(APPEND _exe_name ".exe")
endif()
set(_exe "${_project}/${_exe_name}")
# Multi-config generators place the executable in a config subdirectory.
if(EXISTS "${_project}/${_effective_config}/${_exe_name}")
  set(_exe "${_project}/${_effective_config}/${_exe_name}")
endif()
execute_process(COMMAND "${_exe}"
  RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
message(STATUS "downstream output: ${_out}")
if(NOT _res EQUAL 0)
  message(FATAL_ERROR "downstream run failed (${_res}): ${_err} ${_out}")
endif()
if(NOT _out MATCHES "downstream smoke ok")
  message(FATAL_ERROR "downstream run missing success marker: ${_out}")
endif()
message(STATUS "downstream smoke passed")