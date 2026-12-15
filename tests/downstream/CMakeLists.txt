cmake_minimum_required(VERSION 3.24)
project(zeta-framework-downstream-smoke LANGUAGES CXX)

option(ZETA_FRAMEWORK_SANITIZERS "Match the sanitizer build of zeta-framework" OFF)
if(ZETA_FRAMEWORK_SANITIZERS)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(zeta-framework REQUIRED)

zeta_add_extension(downstream_extension
  SOURCES downstream_extension.cpp
  ABI_VERSION 1)

add_executable(downstream_main main.cpp)
target_link_libraries(downstream_main PRIVATE zeta_framework::zeta_framework)
target_compile_definitions(downstream_main PRIVATE
  DOWNSTREAM_PLUGIN_PATH="$<TARGET_FILE:downstream_extension>")
add_dependencies(downstream_main downstream_extension)