function(zeta_framework_add_test name source)
  add_executable(zf_${name} ${source})
  target_link_libraries(zf_${name} PRIVATE zeta_framework)
  target_include_directories(zf_${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../src)
  add_test(NAME ${name} COMMAND zf_${name})
  if(ZETA_FRAMEWORK_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-resource-dir OUTPUT_VARIABLE _zf_resdir OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(EXISTS "${_zf_resdir}/lib/windows")
      set_tests_properties(${name} PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_append:${_zf_resdir}/lib/windows")
    endif()
  endif()
endfunction()

zeta_framework_add_test(sha256 sha256_test.cpp)
zeta_framework_add_test(objects objects_test.cpp)
zeta_framework_add_test(object_jobs object_jobs_test.cpp)
zeta_framework_add_test(object_rollout object_rollout_test.cpp)
zeta_framework_add_test(object_link object_link_test.cpp)
zeta_framework_add_test(object_host object_host_test.cpp)
zeta_framework_add_test(store store_test.cpp)
zeta_framework_add_test(manifest manifest_test.cpp)
zeta_framework_add_test(watcher watcher_test.cpp)
zeta_framework_add_test(hmr hmr_test.cpp)

zeta_framework_add_test(contribution contribution_test.cpp)
zeta_framework_add_test(sdk sdk_test.cpp)
zeta_framework_add_test(abi abi_test.cpp)
zeta_framework_add_test(loader loader_test.cpp)
zeta_framework_add_test(reconcile reconcile_test.cpp)
zeta_framework_add_test(observability observability_test.cpp)
zeta_framework_add_test(events events_test.cpp)
zeta_framework_add_test(context context_test.cpp)
zeta_framework_add_test(assertions assertions_test.cpp)
zeta_framework_add_test(service_plugin service_plugin_test.cpp)
zeta_framework_add_test(extension_policy extension_policy_test.cpp)
zeta_framework_add_test(resources resources_test.cpp)
zeta_framework_add_test(host_integration host_integration_test.cpp)

zeta_add_extension(sample_extension SOURCES sample_extension.cpp ABI_VERSION 1 INIT_LEVEL 2)
foreach(raw_name raw_extension low_abi_extension future_abi_extension)
  add_library(${raw_name} MODULE ${raw_name}.cpp)
  target_link_libraries(${raw_name} PRIVATE zeta_framework::zeta_framework_sdk)
  target_compile_definitions(${raw_name} PRIVATE ZETA_EXTENSION_BUILDING=1)
endforeach()
target_compile_definitions(zf_abi PRIVATE
  SAMPLE_PLUGIN_PATH="$<TARGET_FILE:sample_extension>"
  RAW_PLUGIN_PATH="$<TARGET_FILE:raw_extension>"
  LOW_PLUGIN_PATH="$<TARGET_FILE:low_abi_extension>"
  FUTURE_PLUGIN_PATH="$<TARGET_FILE:future_abi_extension>")
target_compile_definitions(zf_loader PRIVATE
  SAMPLE_PLUGIN_PATH="$<TARGET_FILE:sample_extension>")
add_dependencies(zf_abi sample_extension raw_extension low_abi_extension future_abi_extension)
add_dependencies(zf_loader sample_extension)
target_compile_definitions(zf_host_integration PRIVATE SAMPLE_PLUGIN_PATH="$<TARGET_FILE:sample_extension>")
add_dependencies(zf_host_integration sample_extension)
add_executable(plugin_process_host plugin_process_host.cpp)
target_link_libraries(plugin_process_host PRIVATE zeta_framework)
zeta_framework_add_test(process process_test.cpp)
target_compile_definitions(zf_process PRIVATE PROCESS_HOST_PATH="$<TARGET_FILE:plugin_process_host>")
add_dependencies(zf_process plugin_process_host)
add_test(NAME downstream_smoke COMMAND ${CMAKE_COMMAND}
  -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
  -DBUILD_DIR=${CMAKE_BINARY_DIR}
  -DBUILD_ROOT=${CMAKE_BINARY_DIR}/downstream-smoke
  -DGENERATOR=${CMAKE_GENERATOR}
  -DCXX_COMPILER=${CMAKE_CXX_COMPILER}
  -DBUILD_TYPE=${CMAKE_BUILD_TYPE}
  -DSANITIZERS=${ZETA_FRAMEWORK_SANITIZERS}
  -P ${CMAKE_CURRENT_SOURCE_DIR}/downstream_smoke.cmake)
set_tests_properties(downstream_smoke PROPERTIES TIMEOUT 900)
if(ZETA_FRAMEWORK_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-resource-dir OUTPUT_VARIABLE _zf_smoke_resdir OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(EXISTS "${_zf_smoke_resdir}/lib/windows")
    set_tests_properties(downstream_smoke PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_append:${_zf_smoke_resdir}/lib/windows")
  endif()
endif()
add_test(NAME count_gate COMMAND ${CMAKE_COMMAND}
  -DTEST_FILE=${CMAKE_BINARY_DIR}/tests/CTestTestfile.cmake
  -DBUILD_DIR=${CMAKE_BINARY_DIR}
  -DBASELINE_FILE=${CMAKE_CURRENT_SOURCE_DIR}/baseline_count.txt
  -P ${CMAKE_CURRENT_SOURCE_DIR}/count_gate.cmake)
set_tests_properties(count_gate PROPERTIES TIMEOUT 120)