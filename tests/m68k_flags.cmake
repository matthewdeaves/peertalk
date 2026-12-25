# The flags of a 68000 build that names no build type, listed by configuring as
# Retro68 does (nothing is compiled): every file optimised and without
# -ffold-mem-offsets, and as a part of another project PeerTalk's own files
# still without it.
function(commands result source)
    file(REMOVE_RECURSE ${BIN})
    execute_process(COMMAND ${CMAKE_COMMAND} -S ${source} -B ${BIN}
            -DCMAKE_SYSTEM_NAME=Retro68 -DCMAKE_C_COMPILER=${CC}
            -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
            -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DCMAKE_C_FLAGS=
            -DCLOG_DIR=${CLOG_DIR} -DPEERTALK_BUILD_TESTS=OFF
            -DPEERTALK=${SOURCE}
        OUTPUT_QUIET ERROR_QUIET COMMAND_ERROR_IS_FATAL ANY)
    file(STRINGS ${BIN}/compile_commands.json lines REGEX "\"command\"")
    if(NOT lines)
        message(FATAL_ERROR "no compile command listed")
    endif()
    set(${result} "${lines}" PARENT_SCOPE)
endfunction()

commands(top ${SOURCE})
foreach(line IN LISTS top)
    if(NOT line MATCHES " -O2 " OR NOT line MATCHES " -fno-fold-mem-offsets ")
        message(FATAL_ERROR "not optimised, or folding offsets: ${line}")
    endif()
endforeach()

file(WRITE ${BIN}-parent/CMakeLists.txt
    "cmake_minimum_required(VERSION 3.14)\nproject(parent C)\n"
    "add_subdirectory(\${PEERTALK} peertalk)\n")
commands(sub ${BIN}-parent)
foreach(line IN LISTS sub)
    if(line MATCHES "/src/(core|platform)/" AND
       NOT line MATCHES " -fno-fold-mem-offsets ")
        message(FATAL_ERROR "folding offsets: ${line}")
    endif()
endforeach()
