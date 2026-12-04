cmake_minimum_required(VERSION 3.16)
project(hft_engine)

set(CMAKE_CXX_STANDARD 20)

# Forced Debug build (-O0): fine for debugging, not for latency benchmarks.
set(CMAKE_BUILD_TYPE Debug)

# Uses PKG_CONFIG_PATH to pick the DPDK install (e.g. /usr/local/lib64/pkgconfig for 25.11).
find_package(PkgConfig REQUIRED)
pkg_check_modules(DPDK REQUIRED libdpdk)

add_executable(hft_engine main.cpp)

target_include_directories(hft_engine PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${DPDK_INCLUDE_DIRS}
)

# Full library paths, so the DPDK found above is linked (not another version in /usr/lib64).
target_link_libraries(hft_engine PRIVATE
    ${DPDK_LINK_LIBRARIES}
)

target_compile_options(hft_engine PRIVATE
    ${DPDK_CFLAGS_OTHER}
    -g
    -O0
)
