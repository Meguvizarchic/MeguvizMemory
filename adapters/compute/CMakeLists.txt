cmake_minimum_required(VERSION 3.25)
project(MeguvizMemoryComputeReadBridge VERSION 1.2.2 LANGUAGES CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# This separate opt-in project does not change the Memory core dependency graph.
find_package(MeguvizMemory CONFIG REQUIRED)
find_package(MeguvizCompute CONFIG REQUIRED)
add_library(mgmem_compute_read_bridge STATIC src/compute_read_bridge.cpp)
target_compile_features(mgmem_compute_read_bridge PUBLIC cxx_std_17)
target_compile_options(mgmem_compute_read_bridge PRIVATE
  "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
target_include_directories(mgmem_compute_read_bridge PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(mgmem_compute_read_bridge PUBLIC MeguvizMemory::mgmem MeguvizCompute::core)
set_target_properties(mgmem_compute_read_bridge PROPERTIES EXPORT_NAME read_bridge CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON VISIBILITY_INLINES_HIDDEN ON)
add_library(MeguvizMemoryComputeReadBridge::read_bridge ALIAS mgmem_compute_read_bridge)

option(MGMEM_COMPUTE_BRIDGE_BUILD_ARENA "Build the optional arena import bridge when supported by the Memory SDK" ON)
if(MGMEM_COMPUTE_BRIDGE_BUILD_ARENA)
  include(CheckCXXSourceCompiles)
  set(_mgmem_saved_required_libraries "${CMAKE_REQUIRED_LIBRARIES}")
  set(CMAKE_REQUIRED_LIBRARIES MeguvizMemory::mgmem)
  unset(_mgmem_has_checked_arena_import CACHE)
  check_cxx_source_compiles("#include <mgmem/mgmem.h>
int main() { return static_cast<int>(mgmem_import_external_arena_checked_v1(nullptr, nullptr, nullptr)) + (MGMEM_CAP_ARENA_EXTERNAL_IMPORT != 0); }"
    _mgmem_has_checked_arena_import)
  set(CMAKE_REQUIRED_LIBRARIES "${_mgmem_saved_required_libraries}")
  unset(_mgmem_saved_required_libraries)
  if(_mgmem_has_checked_arena_import)
    # A separate archive preserves the legacy bridge's link-time dependencies.
    add_library(mgmem_compute_arena_read_bridge STATIC src/compute_arena_read_bridge.cpp)
    target_compile_features(mgmem_compute_arena_read_bridge PUBLIC cxx_std_17)
    target_compile_options(mgmem_compute_arena_read_bridge PRIVATE
      "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
      "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
    target_link_libraries(mgmem_compute_arena_read_bridge PUBLIC mgmem_compute_read_bridge)
    set_target_properties(mgmem_compute_arena_read_bridge PROPERTIES EXPORT_NAME arena_read_bridge CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON VISIBILITY_INLINES_HIDDEN ON)
    add_library(MeguvizMemoryComputeReadBridge::arena_read_bridge ALIAS mgmem_compute_arena_read_bridge)
  endif()
endif()

install(TARGETS mgmem_compute_read_bridge EXPORT MeguvizMemoryComputeReadBridgeTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
if(TARGET mgmem_compute_arena_read_bridge)
  install(TARGETS mgmem_compute_arena_read_bridge EXPORT MeguvizMemoryComputeReadBridgeTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT MeguvizMemoryComputeReadBridgeTargets NAMESPACE MeguvizMemoryComputeReadBridge::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMemoryComputeReadBridge)
configure_package_config_file(cmake/MeguvizMemoryComputeReadBridgeConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryComputeReadBridgeConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMemoryComputeReadBridge)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryComputeReadBridgeConfigVersion.cmake
  VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryComputeReadBridgeConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryComputeReadBridgeConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMemoryComputeReadBridge)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../LICENSE")
  install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/../../LICENSE"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../LICENSE-APACHENC"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../NOTICE"
    DESTINATION ${CMAKE_INSTALL_DATADIR}/MeguvizMemoryComputeReadBridge/licenses)
endif()

option(MGMEM_COMPUTE_BRIDGE_BUILD_TESTS "Build scoped real-SDK bridge tests" ON)
if(MGMEM_COMPUTE_BRIDGE_BUILD_TESTS)
  enable_testing()
  find_package(Threads REQUIRED)
  include(CheckCXXSourceCompiles)
  set(_mgc_saved_required_libraries "${CMAKE_REQUIRED_LIBRARIES}")
  set(CMAKE_REQUIRED_LIBRARIES MeguvizCompute::core)
  unset(_mgc_has_content_lifetime CACHE)
  check_cxx_source_compiles("#include <meguviz/compute.h>
int main() { MgcLeaseDesc d{}; d.content_context = nullptr; d.retain_content = nullptr; d.release_content = nullptr; return d.content_context != nullptr || d.retain_content != nullptr || d.release_content != nullptr; }" _mgc_has_content_lifetime)
  set(CMAKE_REQUIRED_LIBRARIES "${_mgc_saved_required_libraries}")
  unset(_mgc_saved_required_libraries)
  option(MGMEM_COMPUTE_BRIDGE_REQUIRE_CONTENT_LIFETIME_TEST "Require real SDK content-lifetime fields" OFF)
  if(MGMEM_COMPUTE_BRIDGE_REQUIRE_CONTENT_LIFETIME_TEST AND NOT _mgc_has_content_lifetime)
    message(FATAL_ERROR "The selected Compute SDK has no content-lifetime fields")
  endif()
  add_executable(mgmem_compute_read_bridge_tests tests/read_bridge_tests.cpp)
  target_compile_features(mgmem_compute_read_bridge_tests PRIVATE cxx_std_17)
  target_compile_options(mgmem_compute_read_bridge_tests PRIVATE
    "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
  set_target_properties(mgmem_compute_read_bridge_tests PROPERTIES CXX_EXTENSIONS OFF)
  target_link_libraries(mgmem_compute_read_bridge_tests PRIVATE mgmem_compute_read_bridge Threads::Threads)
  if(_mgc_has_content_lifetime)
    target_compile_definitions(mgmem_compute_read_bridge_tests PRIVATE MGMEM_COMPUTE_TEST_CONTENT_LIFETIME)
  endif()
  add_test(NAME compute_read_bridge COMMAND mgmem_compute_read_bridge_tests)
  add_test(NAME compute_read_bridge_unmap_violation COMMAND mgmem_compute_read_bridge_tests --violate-unmap)
  if(TARGET mgmem_compute_arena_read_bridge)
    add_executable(mgmem_compute_arena_read_bridge_tests tests/arena_read_bridge_tests.cpp)
    target_compile_features(mgmem_compute_arena_read_bridge_tests PRIVATE cxx_std_17)
    target_compile_options(mgmem_compute_arena_read_bridge_tests PRIVATE
      "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
      "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
    set_target_properties(mgmem_compute_arena_read_bridge_tests PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(mgmem_compute_arena_read_bridge_tests PRIVATE mgmem_compute_arena_read_bridge Threads::Threads)
    add_test(NAME compute_arena_read_bridge COMMAND mgmem_compute_arena_read_bridge_tests)
    add_test(NAME compute_arena_read_bridge_unmap_violation COMMAND mgmem_compute_arena_read_bridge_tests --violate-unmap)
    set_tests_properties(compute_arena_read_bridge compute_arena_read_bridge_unmap_violation PROPERTIES TIMEOUT 30)
    add_executable(mgmem_compute_short_names_e2e tests/short_names_e2e.cpp)
    target_compile_features(mgmem_compute_short_names_e2e PRIVATE cxx_std_17)
    target_compile_options(mgmem_compute_short_names_e2e PRIVATE
      "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
      "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
    set_target_properties(mgmem_compute_short_names_e2e PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(mgmem_compute_short_names_e2e PRIVATE mgmem_compute_arena_read_bridge Threads::Threads)
    add_test(NAME compute_short_names_e2e COMMAND mgmem_compute_short_names_e2e)
    set_tests_properties(compute_short_names_e2e PROPERTIES TIMEOUT 30)
  endif()
  # Fake origin isolates an error that the real Compute contract cannot induce
  # deterministically before Memory admission without a violating concurrent caller.
  add_executable(mgmem_compute_fake_pre_admission tests/fake_pre_admission.cpp src/compute_read_bridge.cpp)
  target_compile_features(mgmem_compute_fake_pre_admission PRIVATE cxx_std_17)
  target_compile_options(mgmem_compute_fake_pre_admission PRIVATE
    "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
  set_target_properties(mgmem_compute_fake_pre_admission PROPERTIES CXX_EXTENSIONS OFF)
  target_include_directories(mgmem_compute_fake_pre_admission PRIVATE include
    $<TARGET_PROPERTY:MeguvizCompute::core,INTERFACE_INCLUDE_DIRECTORIES>)
  target_link_libraries(mgmem_compute_fake_pre_admission PRIVATE MeguvizMemory::mgmem)
  add_test(NAME compute_read_bridge_fake_pre_admission COMMAND mgmem_compute_fake_pre_admission)
  add_executable(mgmem_compute_fake_close_race tests/fake_close_race.cpp src/compute_read_bridge.cpp)
  target_compile_features(mgmem_compute_fake_close_race PRIVATE cxx_std_17)
  target_compile_options(mgmem_compute_fake_close_race PRIVATE
    "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
  set_target_properties(mgmem_compute_fake_close_race PROPERTIES CXX_EXTENSIONS OFF)
  target_compile_definitions(mgmem_compute_fake_close_race PRIVATE MGMEM_COMPUTE_BRIDGE_TESTING)
  target_include_directories(mgmem_compute_fake_close_race PRIVATE include
    $<TARGET_PROPERTY:MeguvizCompute::core,INTERFACE_INCLUDE_DIRECTORIES>)
  target_link_libraries(mgmem_compute_fake_close_race PRIVATE MeguvizMemory::mgmem Threads::Threads)
  add_test(NAME compute_read_bridge_fake_close_race COMMAND mgmem_compute_fake_close_race)
  set_tests_properties(compute_read_bridge compute_read_bridge_unmap_violation compute_read_bridge_fake_pre_admission compute_read_bridge_fake_close_race PROPERTIES TIMEOUT 30)
endif()
