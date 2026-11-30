cmake_minimum_required(VERSION 3.22)
project(sys_disp_gpu_spoof LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
add_library(arm64-v8a SHARED main.cpp)
set_target_properties(arm64-v8a PROPERTIES PREFIX "" OUTPUT_NAME "arm64-v8a")
target_compile_options(arm64-v8a PRIVATE -O2 -fvisibility=hidden -fno-exceptions -fno-rtti)
target_link_options(arm64-v8a PRIVATE -Wl,--gc-sections -s)
target_link_libraries(arm64-v8a log dl)
