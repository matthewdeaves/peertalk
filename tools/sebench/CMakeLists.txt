# What an empty PT_Poll costs on a 68000; run.sh builds and measures it.
cmake_minimum_required(VERSION 3.14)
project(sebench C)

set(PEERTALK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../.. peertalk)

add_application(sebench sebench.c TYPE APPL CREATOR PTbn)
target_link_libraries(sebench peertalk clog)
