# What PeerTalk's own code costs on a 68000.  Needs Retro68 and GameKit's
# simulator; not part of the library's build.
#
#   cmake -S tools/cost68k -B build-cost \
#     -DCMAKE_TOOLCHAIN_FILE=<retro68.toolchain.cmake> \
#     -DCLOG_DIR=<clog> -DSIM68K_DIR=<gamekit>/tools/sim68k
#   cmake --build build-cost --target cost
cmake_minimum_required(VERSION 3.14)
project(peertalk_cost C)

if(NOT SIM68K_DIR OR NOT CLOG_DIR)
    message(FATAL_ERROR "give -DSIM68K_DIR=... and -DCLOG_DIR=...")
endif()
set(HOST_CC gcc CACHE STRING "compiler of this machine, for the simulator")
set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)

# Compiled as GameKit compiles the games; logging compiled out.
add_library(cost_objects OBJECT cost.c
    ${ROOT}/src/core/pt_core.c ${ROOT}/src/core/pt_memory.c
    ${ROOT}/src/core/pt_discovery.c ${ROOT}/src/core/pt_messaging.c
    ${ROOT}/src/core/pt_link.c)
target_include_directories(cost_objects PRIVATE
    ${ROOT}/include ${ROOT}/src/core ${CLOG_DIR}/include ${SIM68K_DIR})
target_compile_definitions(cost_objects PRIVATE PT_PLATFORM_MACTCP CLOG_STRIP)
target_compile_options(cost_objects PRIVATE
    -std=gnu89 -O2 -ffunction-sections -fdata-sections -Wall)

# Linked by hand: there is no Mac about the program.
string(REGEX REPLACE "gcc$" "ld.real" SIM_LD ${CMAKE_C_COMPILER})
foreach(lib c gcc)
    execute_process(COMMAND ${CMAKE_C_COMPILER} -print-file-name=lib${lib}.a
        OUTPUT_VARIABLE lib_${lib} OUTPUT_STRIP_TRAILING_WHITESPACE)
endforeach()

add_custom_command(OUTPUT sim68k DEPENDS ${SIM68K_DIR}/sim.c
    COMMAND ${HOST_CC} -O2 -o sim68k ${SIM68K_DIR}/sim.c)
add_custom_command(OUTPUT cost.elf COMMAND_EXPAND_LISTS
    DEPENDS cost_objects $<TARGET_OBJECTS:cost_objects> ${SIM68K_DIR}/link.ld
    COMMAND ${SIM_LD} --gc-sections -e Begin -T ${SIM68K_DIR}/link.ld
        -o cost.elf $<TARGET_OBJECTS:cost_objects> ${lib_c} ${lib_gcc})
add_custom_target(cost COMMAND ./sim68k cost.elf
    DEPENDS sim68k cost.elf VERBATIM)
