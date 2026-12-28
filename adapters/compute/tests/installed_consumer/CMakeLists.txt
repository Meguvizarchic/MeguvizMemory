cmake_minimum_required(VERSION 3.25)
project(InstalledComputeBridgeConsumer LANGUAGES CXX)
find_package(MeguvizMemoryComputeReadBridge CONFIG REQUIRED COMPONENTS read_bridge)
find_package(Threads REQUIRED)
add_executable(installed_bridge_consumer ../read_bridge_tests.cpp)
target_compile_features(installed_bridge_consumer PRIVATE cxx_std_17)
target_compile_options(installed_bridge_consumer PRIVATE
  "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive-;/utf-8>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra;-Wpedantic>")
set_target_properties(installed_bridge_consumer PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(installed_bridge_consumer PRIVATE MeguvizMemoryComputeReadBridge::read_bridge Threads::Threads)
