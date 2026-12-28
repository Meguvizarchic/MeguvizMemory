cmake_minimum_required(VERSION 3.25)
project(MeguvizMemoryComputeHostBridge VERSION 1.2.2 LANGUAGES C CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(MeguvizMemory CONFIG REQUIRED)
find_package(MeguvizCompute CONFIG REQUIRED)
include(CheckCXXSourceCompiles)
set(_host_bridge_saved_libraries "${CMAKE_REQUIRED_LIBRARIES}")
set(CMAKE_REQUIRED_LIBRARIES MeguvizCompute::core)
unset(MGC_HAS_HOST_IMPORT CACHE)
check_cxx_source_compiles("#include <meguviz/compute.h>
int main() { return static_cast<int>(mgc_resource_import_host_v1(nullptr, nullptr, nullptr, nullptr)); }" MGC_HAS_HOST_IMPORT)
set(CMAKE_REQUIRED_LIBRARIES "${_host_bridge_saved_libraries}")
unset(_host_bridge_saved_libraries)
if(NOT MGC_HAS_HOST_IMPORT)
  message(FATAL_ERROR "Compute SDK requires mgc_resource_import_host_v1")
endif()
add_library(mgmem_compute_host_bridge STATIC src/compute_host_bridge.cpp src/compute_transfer.cpp src/compute_stage.cpp)
target_compile_features(mgmem_compute_host_bridge PUBLIC cxx_std_17)
target_compile_options(mgmem_compute_host_bridge PRIVATE
  "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
target_include_directories(mgmem_compute_host_bridge PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(mgmem_compute_host_bridge PUBLIC MeguvizMemory::mgmem MeguvizCompute::core)
set_target_properties(mgmem_compute_host_bridge PROPERTIES EXPORT_NAME host_bridge CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON VISIBILITY_INLINES_HIDDEN ON)
add_library(MeguvizMemoryComputeHostBridge::host_bridge ALIAS mgmem_compute_host_bridge)
install(TARGETS mgmem_compute_host_bridge EXPORT MeguvizMemoryComputeHostBridgeTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT MeguvizMemoryComputeHostBridgeTargets NAMESPACE MeguvizMemoryComputeHostBridge:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMemoryComputeHostBridge)
configure_package_config_file(cmake/MeguvizMemoryComputeHostBridgeConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryComputeHostBridgeConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMemoryComputeHostBridge)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryComputeHostBridgeConfigVersion.cmake
  VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryComputeHostBridgeConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryComputeHostBridgeConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMemoryComputeHostBridge)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../LICENSE")
  install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/../../LICENSE"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../LICENSE-APACHENC"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../NOTICE"
    DESTINATION ${CMAKE_INSTALL_DATADIR}/MeguvizMemoryComputeHostBridge/licenses)
endif()
option(MGMEM_COMPUTE_HOST_BRIDGE_BUILD_TESTS "Build scoped host-resource bridge tests" ON)
if(MGMEM_COMPUTE_HOST_BRIDGE_BUILD_TESTS)
  enable_testing()
  find_package(Threads REQUIRED)
  add_executable(mgmem_compute_host_bridge_tests tests/compute_host_bridge_tests.cpp)
  target_compile_features(mgmem_compute_host_bridge_tests PRIVATE cxx_std_17)
  target_compile_options(mgmem_compute_host_bridge_tests PRIVATE
    "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
  set_target_properties(mgmem_compute_host_bridge_tests PROPERTIES CXX_EXTENSIONS OFF)
  target_link_libraries(mgmem_compute_host_bridge_tests PRIVATE mgmem_compute_host_bridge Threads::Threads)
  add_test(NAME compute_host_bridge COMMAND mgmem_compute_host_bridge_tests)
  set_tests_properties(compute_host_bridge PROPERTIES TIMEOUT 30)
  add_executable(mgmem_compute_host_short_c tests/short_names.c)
  target_compile_features(mgmem_compute_host_short_c PRIVATE c_std_11)
  target_compile_options(mgmem_compute_host_short_c PRIVATE
    "$<$<C_COMPILER_ID:MSVC>:/W4;/utf-8>"
    "$<$<NOT:$<C_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
  target_link_libraries(mgmem_compute_host_short_c PRIVATE mgmem_compute_host_bridge)
  add_test(NAME compute_host_short_c COMMAND mgmem_compute_host_short_c)
  add_executable(mgmem_compute_host_short_cpp tests/short_names_cpp.cpp)
  target_compile_features(mgmem_compute_host_short_cpp PRIVATE cxx_std_17)
  target_compile_options(mgmem_compute_host_short_cpp PRIVATE
    "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
  set_target_properties(mgmem_compute_host_short_cpp PROPERTIES CXX_EXTENSIONS OFF)
  target_link_libraries(mgmem_compute_host_short_cpp PRIVATE mgmem_compute_host_bridge)
  add_test(NAME compute_host_short_cpp COMMAND mgmem_compute_host_short_cpp)
  add_executable(mgmem_compute_transfer_tests tests/compute_transfer_tests.cpp)
  target_compile_features(mgmem_compute_transfer_tests PRIVATE cxx_std_17)
  target_compile_options(mgmem_compute_transfer_tests PRIVATE
    "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
  set_target_properties(mgmem_compute_transfer_tests PROPERTIES CXX_EXTENSIONS OFF)
  target_link_libraries(mgmem_compute_transfer_tests PRIVATE mgmem_compute_host_bridge Threads::Threads)
  add_test(NAME compute_transfer COMMAND mgmem_compute_transfer_tests)
  set_tests_properties(compute_transfer PROPERTIES TIMEOUT 30)
  add_executable(mgmem_compute_stage_tests tests/compute_stage_tests.cpp)
  target_compile_features(mgmem_compute_stage_tests PRIVATE cxx_std_17)
  target_compile_options(mgmem_compute_stage_tests PRIVATE
    "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
  set_target_properties(mgmem_compute_stage_tests PROPERTIES CXX_EXTENSIONS OFF)
  target_link_libraries(mgmem_compute_stage_tests PRIVATE mgmem_compute_host_bridge Threads::Threads)
  add_test(NAME compute_stage COMMAND mgmem_compute_stage_tests)
  set_tests_properties(compute_stage PROPERTIES TIMEOUT 45)

  add_executable(mgmem_compute_stage_fake tests/compute_stage_fake.cpp src/compute_stage.cpp)
  target_compile_features(mgmem_compute_stage_fake PRIVATE cxx_std_17)
  target_compile_options(mgmem_compute_stage_fake PRIVATE
    "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
  set_target_properties(mgmem_compute_stage_fake PROPERTIES CXX_EXTENSIONS OFF)
  target_include_directories(mgmem_compute_stage_fake PRIVATE include
    $<TARGET_PROPERTY:MeguvizCompute::core,INTERFACE_INCLUDE_DIRECTORIES>)
  target_link_libraries(mgmem_compute_stage_fake PRIVATE MeguvizMemory::mgmem)
  add_test(NAME compute_stage_fake COMMAND mgmem_compute_stage_fake)
  set_tests_properties(compute_stage_fake PROPERTIES TIMEOUT 30)
endif()
