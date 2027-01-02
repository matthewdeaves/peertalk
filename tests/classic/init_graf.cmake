# Every program of ours that runs on a classic Mac sets QuickDraw up before it
# uses PeerTalk: PT_Shutdown may call SystemTask, which follows a pointer that
# only InitGraf sets (a bomb on a 68000 when it happens to be odd).
# cmake -DSOURCE=<repo> -P tests/classic/init_graf.cmake

file(GLOB programs "${SOURCE}/examples/*.c" "${SOURCE}/examples/*/*.c"
     "${SOURCE}/tests/*.c" "${SOURCE}/tools/*/*.c")
set(seen 0)
set(failures 0)
foreach(program IN LISTS programs)
    file(RELATIVE_PATH name "${SOURCE}" "${program}")
    file(READ "${program}" text)
    # a program is classic if it names the Mac's headers or our test helpers
    if(NOT text MATCHES "int main *\\(" OR NOT text MATCHES
       "#include [<\"](Devices|Events|Quickdraw|Windows|Memory|test_common)\\.h")
        continue()
    endif()
    math(EXPR seen "${seen} + 1")
    string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/" "" code "${text}")
    if(code MATCHES "(InitGraf|test_init_toolbox|test_start) *\\(")
        continue()
    endif()
    # Retro68's console calls InitGraf at the first printf.
    get_filename_component(folder "${program}" DIRECTORY)
    if(EXISTS "${folder}/CMakeLists.txt")
        file(READ "${folder}/CMakeLists.txt" build)
        string(FIND "${code}" "int main" at)
        string(SUBSTRING "${code}" ${at} -1 body)
        string(FIND "${body}" "printf(" said)
        string(FIND "${body}" "= start(" used)
        if(build MATCHES "add_application\\([^)]* CONSOLE" AND
           said GREATER -1 AND said LESS used)
            continue()
        endif()
    endif()
    message("FAIL  ${name} never calls InitGraf")
    math(EXPR failures "${failures} + 1")
endforeach()

file(READ "${SOURCE}/tests/test_common.h" common)
if(NOT common MATCHES "InitGraf *\\(")
    message("FAIL  tests/test_common.h no longer calls InitGraf")
    math(EXPR failures "${failures} + 1")
endif()
if(seen LESS 8)
    message("FAIL  only ${seen} classic programs were found")
    math(EXPR failures "${failures} + 1")
endif()
if(failures)
    message(FATAL_ERROR "${failures} classic programs or more are wrong")
endif()
message("ok    ${seen} classic programs set QuickDraw up")
