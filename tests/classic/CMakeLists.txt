# The MacTCP and Open Transport backends, built for the host against fake
# transports. The stand-in headers in stubs/ are not Apple's, so a real cross
# build is still needed.
get_target_property(clog_dir clog SOURCE_DIR)
set(src ${PROJECT_SOURCE_DIR}/src)

# The test list is asked for and run by hand below, so a cross build's emulator
# has to be named there. Empty in a host build.
set(emulator "")
foreach(word IN LISTS CMAKE_CROSSCOMPILING_EMULATOR)
    string(APPEND emulator "\"${word}\" ")
endforeach()

foreach(backend mactcp ot)
    if(backend STREQUAL "mactcp")
        set(define PT_PLATFORM_MACTCP)
        set(source mactcp/pt_mactcp.c)
    else()
        set(define PT_PLATFORM_OT)
        set(source opentransport/pt_ot.c)
    endif()

    # The backend itself, warnings as errors. pt_link.c is here to keep its
    # log: every test fails on a move it does not allow.
    add_library(classic_${backend} OBJECT
        ${src}/platform/${source} ${src}/platform/mac/pt_mac_system.c
        ${src}/core/pt_link.c)
    target_compile_options(classic_${backend} PRIVATE -Werror
        -Wdeclaration-after-statement)
    # So that a log line from interrupt code is seen (fake_common.c).
    target_compile_definitions(classic_${backend} PRIVATE
        clog_write=fake_clog_write)

    add_executable(test_${backend}
        $<TARGET_OBJECTS:classic_${backend}>
        ${src}/core/pt_core.c ${src}/core/pt_memory.c
        ${src}/core/pt_discovery.c ${src}/core/pt_messaging.c
        fake_${backend}.c fake_common.c fake_toolbox.c test_backend.c
        ${clog_dir}/src/clog_posix.c)
    target_compile_definitions(test_${backend} PRIVATE CLOG_STRIP)
    target_compile_options(test_${backend} PRIVATE -Wno-overlength-strings)

    foreach(target classic_${backend} test_${backend})
        set_target_properties(${target} PROPERTIES C_STANDARD 90)
        target_compile_definitions(${target} PRIVATE ${define})
        target_include_directories(${target} PRIVATE
            stubs . ${PROJECT_SOURCE_DIR}/include ${src}/core
            ${clog_dir}/include)
        target_compile_options(${target} PRIVATE -g -Wall -Wextra
            -Wno-unused-parameter)
    endforeach()

    # Under a test launcher (mutation testing, tools/mutants.cmake) the
    # program is one test: it runs every case itself.
    if(CMAKE_TEST_LAUNCHER)
        add_test(NAME classic_${backend} COMMAND test_${backend} all)
        continue()
    endif()

    # One ctest test for each name the program lists, so it is asked when
    # ctest runs. No list (not built, or broken) is a failing test.
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${backend}-tests.cmake
         CONTENT "execute_process(COMMAND ${emulator}\"$<TARGET_FILE:test_${backend}>\"
                OUTPUT_VARIABLE names RESULT_VARIABLE result TIMEOUT 20)
string(REGEX MATCHALL \"[^\\n]+\" names \"\${names}\")
if(NOT result EQUAL 0 OR NOT names)
    add_test(classic_${backend} false)
endif()
foreach(name IN LISTS names)
    add_test(classic_${backend}.\${name} ${emulator}\"$<TARGET_FILE:test_${backend}>\" \${name})
    set_tests_properties(classic_${backend}.\${name} PROPERTIES TIMEOUT 20)
endforeach()
")
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
                 ${CMAKE_CURRENT_BINARY_DIR}/${backend}-tests.cmake)
endforeach()

add_test(NAME classic_programs_init_graf
         COMMAND ${CMAKE_COMMAND} -DSOURCE=${PROJECT_SOURCE_DIR}
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/init_graf.cmake)
