# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

cmake_minimum_required(VERSION 3.25)
project(MeguvizMemoryFuzz LANGUAGES CXX)

include(CheckCXXSourceCompiles)
find_package(Threads REQUIRED)

get_filename_component(MGMEM_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

set(MGMEM_FUZZ_ENGINE "AUTO" CACHE STRING "Fuzz driver engine: AUTO, LIBFUZZER, or STANDALONE")
set_property(CACHE MGMEM_FUZZ_ENGINE PROPERTY STRINGS AUTO LIBFUZZER STANDALONE)
if(MSVC)
  option(MGMEM_FUZZ_SANITIZE "Enable ASan+UBSan instrumentation for fuzz targets" OFF)
else()
  option(MGMEM_FUZZ_SANITIZE "Enable ASan+UBSan instrumentation for fuzz targets" ON)
endif()

set(_mgmem_use_libfuzzer OFF)
if(MGMEM_FUZZ_ENGINE STREQUAL "LIBFUZZER" OR MGMEM_FUZZ_ENGINE STREQUAL "AUTO")
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT MSVC)
    set(_saved_flags "${CMAKE_REQUIRED_FLAGS}")
    set(_saved_link "${CMAKE_REQUIRED_LINK_OPTIONS}")
    if(MGMEM_FUZZ_SANITIZE)
      set(_probe_san "-fsanitize=fuzzer,address,undefined")
    else()
      set(_probe_san "-fsanitize=fuzzer")
    endif()
    set(CMAKE_REQUIRED_FLAGS "${_probe_san}")
    set(CMAKE_REQUIRED_LINK_OPTIONS "${_probe_san}")
    unset(_mgmem_has_libfuzzer CACHE)
    check_cxx_source_compiles(
      "#include <cstddef>
#include <cstdint>
extern \"C\" int LLVMFuzzerTestOneInput(const uint8_t *, size_t) { return 0; }"
      _mgmem_has_libfuzzer)
    set(CMAKE_REQUIRED_FLAGS "${_saved_flags}")
    set(CMAKE_REQUIRED_LINK_OPTIONS "${_saved_link}")
    if(_mgmem_has_libfuzzer)
      set(_mgmem_use_libfuzzer ON)
    elseif(MGMEM_FUZZ_ENGINE STREQUAL "LIBFUZZER")
      message(FATAL_ERROR "MGMEM_FUZZ_ENGINE=LIBFUZZER requested, but compiler lacks libFuzzer runtime")
    endif()
  elseif(MGMEM_FUZZ_ENGINE STREQUAL "LIBFUZZER")
    message(FATAL_ERROR "MGMEM_FUZZ_ENGINE=LIBFUZZER requires Clang")
  endif()
elseif(NOT MGMEM_FUZZ_ENGINE STREQUAL "STANDALONE")
  message(FATAL_ERROR "Unsupported MGMEM_FUZZ_ENGINE=${MGMEM_FUZZ_ENGINE} (expected AUTO, LIBFUZZER, or STANDALONE)")
endif()

function(mgmem_configure_fuzz_target target)
  target_compile_features(${target} PRIVATE cxx_std_17)
  set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
  target_compile_definitions(${target} PRIVATE MGMEM_STATIC)
  target_include_directories(${target} PRIVATE "${MGMEM_ROOT}/include" "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(${target} PRIVATE Threads::Threads)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  if(_mgmem_use_libfuzzer)
    target_compile_definitions(${target} PRIVATE MGMEM_FUZZ_USE_LIBFUZZER=1)
    if(MGMEM_FUZZ_SANITIZE)
      target_compile_options(${target} PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -O1 -g)
      target_link_options(${target} PRIVATE -fsanitize=fuzzer,address,undefined)
    else()
      target_compile_options(${target} PRIVATE -fsanitize=fuzzer -fno-omit-frame-pointer -O1 -g)
      target_link_options(${target} PRIVATE -fsanitize=fuzzer)
    endif()
  elseif(MGMEM_FUZZ_SANITIZE AND NOT MSVC)
    target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g)
    target_link_options(${target} PRIVATE -fsanitize=address,undefined)
  endif()
endfunction()

add_executable(fuzz_core_lifecycle
  fuzz_core_lifecycle.cpp
  "${MGMEM_ROOT}/src/mgmem.cpp")
mgmem_configure_fuzz_target(fuzz_core_lifecycle)

add_executable(fuzz_pressure_v2
  fuzz_pressure_v2.cpp
  "${MGMEM_ROOT}/src/mgmem.cpp"
  "${MGMEM_ROOT}/adapters/android/native/pressure.cpp")
mgmem_configure_fuzz_target(fuzz_pressure_v2)

add_executable(fuzz_gpu_ahb_gles_state
  fuzz_gpu_ahb_gles_state.cpp
  "${MGMEM_ROOT}/src/mgmem.cpp"
  "${MGMEM_ROOT}/adapters/gpu_ahb_gles/src/ahb_upload.cpp"
  "${MGMEM_ROOT}/adapters/gpu_ahb_gles/src/platform_gl.cpp")
mgmem_configure_fuzz_target(fuzz_gpu_ahb_gles_state)
target_compile_definitions(fuzz_gpu_ahb_gles_state PRIVATE MGMEM_AHB_GLES_TESTING)
target_include_directories(fuzz_gpu_ahb_gles_state PRIVATE
  "${MGMEM_ROOT}/adapters/gpu_ahb_gles/include"
  "${MGMEM_ROOT}/adapters/gpu_ahb_gles/src"
  "${MGMEM_ROOT}/adapters/compute_gpu_ahb/include"
  "${MGMEM_ROOT}/adapters/common"
  "${MGMEM_ROOT}/adapters/gpu_ahb_gles/tests/fake/egl")
if(WIN32)
  target_include_directories(fuzz_gpu_ahb_gles_state PRIVATE
    "${MGMEM_ROOT}/adapters/gpu_ahb_gles/tests/fake/posix")
endif()

if(NOT _mgmem_use_libfuzzer)
  enable_testing()
  foreach(target IN ITEMS fuzz_core_lifecycle fuzz_pressure_v2 fuzz_gpu_ahb_gles_state)
    add_test(NAME ${target}_smoke COMMAND ${target} --iters=20000 --seed=0x20261228)
    set_tests_properties(${target}_smoke PROPERTIES TIMEOUT 120)
    if(MGMEM_FUZZ_SANITIZE AND NOT MSVC)
      set_tests_properties(${target}_smoke PROPERTIES
        ENVIRONMENT "ASAN_OPTIONS=detect_leaks=1:halt_on_error=1;UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1")
    endif()
  endforeach()
endif()
