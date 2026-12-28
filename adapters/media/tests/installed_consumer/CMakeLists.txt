cmake_minimum_required(VERSION 3.25)
project(InstalledMediaBridgeConsumer LANGUAGES C CXX)
if(REQUIRE_ARENA)
  find_package(MeguvizMemoryMediaReadBridge CONFIG REQUIRED COMPONENTS arena_read_bridge)
  set(_media_target MeguvizMemoryMediaReadBridge::arena_read_bridge)
else()
  find_package(MeguvizMemoryMediaReadBridge CONFIG REQUIRED COMPONENTS read_bridge)
  set(_media_target MeguvizMemoryMediaReadBridge::read_bridge)
endif()
add_executable(media_bridge_system_consumer system_consumer.c)
target_compile_features(media_bridge_system_consumer PRIVATE c_std_11)
target_compile_options(media_bridge_system_consumer PRIVATE
  "$<$<C_COMPILER_ID:MSVC>:/W4;/utf-8>"
  "$<$<NOT:$<C_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
target_link_libraries(media_bridge_system_consumer PRIVATE ${_media_target})
add_executable(media_short_system_c short_system.c)
target_compile_features(media_short_system_c PRIVATE c_std_11)
target_compile_options(media_short_system_c PRIVATE
  "$<$<C_COMPILER_ID:MSVC>:/W4;/utf-8>"
  "$<$<NOT:$<C_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
target_link_libraries(media_short_system_c PRIVATE ${_media_target})
add_executable(media_short_system_cpp short_system_cpp.cpp)
target_compile_features(media_short_system_cpp PRIVATE cxx_std_17)
target_compile_options(media_short_system_cpp PRIVATE
  "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
set_target_properties(media_short_system_cpp PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(media_short_system_cpp PRIVATE ${_media_target})
if(REQUIRE_ARENA)
  target_compile_definitions(media_short_system_cpp PRIVATE MGMEM_TEST_INSTALLED_ARENA)
endif()
