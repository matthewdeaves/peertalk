# A complete build file for a program that uses PeerTalk, for a classic Mac
# or anything else. In your own project, set PEERTALK_DIR to your copy.
#
#   cmake -B build && cmake --build build
#   classic Mac: add -DCMAKE_TOOLCHAIN_FILE=.../retro68.toolchain.cmake
cmake_minimum_required(VERSION 3.14)
project(hello C CXX)    # CXX as well: a CONSOLE program links it

if(NOT PEERTALK_DIR)
    set(PEERTALK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../..)
endif()
set(PEERTALK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${PEERTALK_DIR} peertalk)

if(COMMAND add_application)
    # CONSOLE gives printf a window. The SIZE resource asks for the memory
    # PeerTalk needs; Mac OS 9 opens a Carbon program only with Carbon's own.
    if(CMAKE_SYSTEM_NAME MATCHES "RetroCarbon")
        set(HELLO_SIZE ${PEERTALK_DIR}/examples/classic/size-carbon.r)
    else()
        set(HELLO_SIZE ${PEERTALK_DIR}/examples/classic/size.r)
    endif()
    add_application(hello hello.c ${HELLO_SIZE} CONSOLE)
else()
    add_executable(hello hello.c)
endif()
# No PRIVATE here: with CONSOLE, add_application links without it, and CMake
# does not take both forms for one program.
target_link_libraries(hello peertalk clog)
