# The flags of a 68000 build that names no build type, listed by configuring as
# Retro68 does (nothing is compiled): every file optimised and without
# -ffold-mem-offsets, and as a part of another project PeerTalk's own files and
# clog's still so, and whatever links it without -ffold-mem-offsets.  A compiler
# that does not know the flag is not given it, and a project that says itself
# how to optimise is not overruled.
function(commands result source takes)       # more arguments go to cmake
    file(REMOVE_RECURSE ${BIN})
    execute_process(COMMAND ${CMAKE_COMMAND} -S ${source} -B ${BIN}
            -DCMAKE_SYSTEM_NAME=Retro68 -DCMAKE_C_COMPILER=${CC}
            -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
            -DPT_HAS_NO_FOLD_MEM_OFFSETS=${takes}
            -DCLOG_HAS_NO_FOLD_MEM_OFFSETS=${takes}
            -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DCMAKE_C_FLAGS=
            -DCLOG_DIR=${CLOG_DIR} -DPEERTALK_BUILD_TESTS=OFF
            -DPEERTALK=${SOURCE} ${ARGN}
        OUTPUT_QUIET ERROR_QUIET COMMAND_ERROR_IS_FATAL ANY)
    file(STRINGS ${BIN}/compile_commands.json lines REGEX "\"command\"")
    if(NOT lines)
        message(FATAL_ERROR "no compile command listed")
    endif()
    set(${result} "${lines}" PARENT_SCOPE)
endfunction()

commands(top ${SOURCE} 1)
foreach(line IN LISTS top)
    if(NOT line MATCHES " -O2 " OR NOT line MATCHES " -fno-fold-mem-offsets ")
        message(FATAL_ERROR "not optimised, or folding offsets: ${line}")
    endif()
endforeach()

file(WRITE ${BIN}-parent/app.c "int main(void) { return 0; }\n")
file(WRITE ${BIN}-parent/CMakeLists.txt
    "cmake_minimum_required(VERSION 3.14)\nproject(parent C)\n"
    "add_subdirectory(\${PEERTALK} peertalk)\n"
    "add_executable(app app.c)\n"
    "target_link_libraries(app PRIVATE peertalk)\n")
commands(sub ${BIN}-parent 1)
set(app FALSE)
foreach(line IN LISTS sub)
    if(line MATCHES "(/src/(core|platform)/|app\\.c)")
        if(line MATCHES "app\\.c")
            set(app TRUE)
        endif()
        if(NOT line MATCHES " -fno-fold-mem-offsets ")
            message(FATAL_ERROR "folding offsets: ${line}")
        endif()
    endif()
endforeach()
if(NOT app)
    message(FATAL_ERROR "the application's own file was not listed")
endif()

set(libraries 0)
foreach(line IN LISTS sub)
    if(line MATCHES "(/src/(core|platform)/|clog_mac\\.c)")
        math(EXPR libraries "${libraries} + 1")
        if(NOT line MATCHES " -O2 ")
            message(FATAL_ERROR "not optimised in a project that adds it: ${line}")
        endif()
    endif()
endforeach()
if(libraries LESS 5)
    message(FATAL_ERROR "only ${libraries} files of the libraries were listed")
endif()

foreach(own "-DCMAKE_C_FLAGS=-O1" "-DCMAKE_BUILD_TYPE=Debug")
    commands(said ${BIN}-parent 1 ${own})
    foreach(line IN LISTS said)
        if(line MATCHES " -O2 ")
            message(FATAL_ERROR "${own} is overruled: ${line}")
        endif()
    endforeach()
endforeach()

commands(old ${BIN}-parent 0)
foreach(line IN LISTS old)
    if(line MATCHES "fold-mem-offsets")
        message(FATAL_ERROR "a compiler that refuses the flag: ${line}")
    endif()
endforeach()
