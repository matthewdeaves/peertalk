cmake_minimum_required(VERSION 3.14)
project(peertalk C)

include(FetchContent)

option(PEERTALK_BUILD_TESTS "Build PeerTalk test and demo applications" ON)

# Platform detection
if(NOT DEFINED PT_PLATFORM)
    if(CMAKE_SYSTEM_NAME MATCHES "Retro68")
        set(PT_PLATFORM "MACTCP")
    elseif(CMAKE_SYSTEM_NAME MATCHES "RetroPPC|RetroCarbon")
        set(PT_PLATFORM "OT")
    else()
        set(PT_PLATFORM "POSIX")
    endif()
endif()

message(STATUS "PeerTalk platform: ${PT_PLATFORM}")

# Everything, clog and the tests included, under the sanitizers.
option(PT_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
if(PT_SANITIZE)
    set(sanitize -fsanitize=address,undefined -fno-sanitize-recover=undefined)
    # _FORTIFY_SOURCE as Ubuntu's compiler has it by itself: some calls get other names,
    # which tests/help/loopnet.c has to know
    add_compile_options(${sanitize} -fno-omit-frame-pointer -g
                        -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2)
    add_link_options(${sanitize})
endif()

# GCC 16.1 for the 68000 loses the offsets of some stores with
# -ffold-mem-offsets, which -O2 turns on. GCC 14 brought the pass; an older
# compiler refuses the flag and has nothing to turn off.
set(PT_M68K_FLAGS "")
if(CMAKE_SYSTEM_NAME STREQUAL "Retro68")
    include(CheckCCompilerFlag)
    check_c_compiler_flag(-fno-fold-mem-offsets PT_HAS_NO_FOLD_MEM_OFFSETS)
    if(PT_HAS_NO_FOLD_MEM_OFFSETS)
        set(PT_M68K_FLAGS -fno-fold-mem-offsets)
    endif()
endif()

# A build of PeerTalk itself that says nothing about optimising is optimised:
# unoptimised, a 68000 takes nearly twice as long. -O2 is what is measured, not
# CMake's Release, which is -O3.
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES
       AND NOT CMAKE_C_FLAGS)
        add_compile_options(-O2)
    endif()
    # clog and the examples too, which do not link through PeerTalk
    add_compile_options(${PT_M68K_FLAGS})
endif()

# --- clog dependency ---
# If the clog target already exists (parent project set it up), use it.
# Otherwise: use local dir if provided, or fetch from GitHub.
if(NOT TARGET clog)
    if(NOT DEFINED CLOG_DIR AND DEFINED ENV{CLOG_DIR})
        set(CLOG_DIR "$ENV{CLOG_DIR}")
    endif()

    if(DEFINED CLOG_DIR)
        message(STATUS "Using local clog: ${CLOG_DIR}")
        set(CLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        add_subdirectory(${CLOG_DIR} ${CMAKE_BINARY_DIR}/clog)
    else()
        message(STATUS "Fetching clog from GitHub")
        FetchContent_Declare(clog
            GIT_REPOSITORY https://github.com/matthewdeaves/clog.git
            GIT_TAG        v1.7.4
            GIT_SHALLOW    TRUE
        )
        set(CLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(clog)
    endif()
endif()

# Core source files (always compiled)
set(CORE_SOURCES
    src/core/pt_core.c
    src/core/pt_memory.c
    src/core/pt_discovery.c
    src/core/pt_messaging.c
    src/core/pt_link.c
    src/core/pt_error.c
)

# Platform-specific source files
if(PT_PLATFORM STREQUAL "POSIX")
    set(PLATFORM_SOURCES src/platform/posix/pt_posix.c)
    set(PLATFORM_DEFINE PT_PLATFORM_POSIX)
elseif(PT_PLATFORM STREQUAL "MACTCP")
    set(PLATFORM_SOURCES src/platform/mactcp/pt_mactcp.c
                         src/platform/mac/pt_mac_system.c)
    set(PLATFORM_DEFINE PT_PLATFORM_MACTCP)
elseif(PT_PLATFORM STREQUAL "OT")
    set(PLATFORM_SOURCES src/platform/opentransport/pt_ot.c
                         src/platform/mac/pt_mac_system.c)
    set(PLATFORM_DEFINE PT_PLATFORM_OT)
else()
    message(FATAL_ERROR "Unknown PT_PLATFORM: ${PT_PLATFORM}")
endif()

# Static library
add_library(peertalk STATIC ${CORE_SOURCES} ${PLATFORM_SOURCES})
# A classic Mac links 8 peers. A program that wants the memory of the eighth
# back may build with fewer (docs/details.md says what 8 links take).
if(DEFINED PT_MAC_MAX_PEERS)
    target_compile_definitions(peertalk PRIVATE
        PT_MAC_MAX_PEERS=${PT_MAC_MAX_PEERS})
endif()
target_include_directories(peertalk PUBLIC include)
target_include_directories(peertalk PRIVATE src/core)
target_compile_definitions(peertalk PRIVATE ${PLATFORM_DEFINE})

# C standard and warnings
if(PT_PLATFORM STREQUAL "POSIX")
    set_target_properties(peertalk PROPERTIES C_STANDARD 90)
    target_compile_options(peertalk PRIVATE -Wall -Wextra -Wdeclaration-after-statement)
endif()

# The same flag where PeerTalk is part of another project, for its files and
# for those of whatever links it.
target_compile_options(peertalk PUBLIC ${PT_M68K_FLAGS})

# And -O2 there too, where that project has said nothing of it by now: flags set
# after add_subdirectory do not reach PeerTalk. (Alone, see the top.)
set(PT_OPTIMISE "")
get_directory_property(given COMPILE_OPTIONS)
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR
   AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang"
   AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES
   AND NOT "${CMAKE_C_FLAGS};${given}" MATCHES "(^|[ ;])-O")
    set(PT_OPTIMISE -O2)
endif()
target_compile_options(peertalk PRIVATE ${PT_OPTIMISE})

# Retro68: suppress warnings that Classic Mac headers trigger
if(PT_PLATFORM STREQUAL "MACTCP" OR PT_PLATFORM STREQUAL "OT")
    target_compile_options(peertalk PRIVATE -Wall -Wextra
        -Wno-unknown-pragmas -Wno-unused-parameter)
endif()

# Link clog (target or pre-set cache variable from parent project)
target_link_libraries(peertalk PRIVATE clog)

# OT needs both the application-level wrappers and the core library,
# plus the internet provider library. Library names differ by architecture.
# PRIVATE is enough: what a static library links reaches whoever links it, so a
# program names peertalk alone (the test programs below do).
if(PT_PLATFORM STREQUAL "OT")
    if(CMAKE_SYSTEM_NAME MATCHES "Retro68")
        # 68k OT libraries + SLM dispatch stubs
        find_library(OT_APP_LIB OpenTransportApp)
        find_library(OT_LIB OpenTransport)
        find_library(OT_INET_LIB OpenTptInet)
        # libOpenTransport.a references SLM dispatch symbols resolved at
        # load time on real Macs. Provide stubs to satisfy the linker.
        add_library(ot_slm_stubs STATIC src/platform/opentransport/ot_slm_stubs.c)
    elseif(CMAKE_SYSTEM_NAME MATCHES "RetroCarbon")
        # CarbonLib has Open Transport in it. With the classic libraries linked
        # as well, "CarbonLib could not start up" when the program is opened.
    else()
        # PPC OT libraries
        find_library(OT_APP_LIB OpenTransportAppPPC)
        find_library(OT_LIB OpenTransportLib)
        find_library(OT_INET_LIB OpenTptInternetLib)
    endif()
    if(OT_APP_LIB)
        target_link_libraries(peertalk PRIVATE ${OT_APP_LIB})
    endif()
    if(OT_LIB)
        target_link_libraries(peertalk PRIVATE ${OT_LIB})
    endif()
    if(OT_INET_LIB)
        target_link_libraries(peertalk PRIVATE ${OT_INET_LIB})
    endif()
    if(TARGET ot_slm_stubs)
        target_link_libraries(peertalk PRIVATE ot_slm_stubs)
    endif()
endif()

# The example program (examples/chat.c uses select(), so not on a classic Mac)
if(PT_PLATFORM STREQUAL "POSIX" AND PEERTALK_BUILD_TESTS
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples")
    add_executable(peertalk_chat examples/chat.c)
    set_target_properties(peertalk_chat PROPERTIES C_STANDARD 90)
    target_compile_options(peertalk_chat PRIVATE -Wall -Wextra -Wdeclaration-after-statement)
    target_link_libraries(peertalk_chat PRIVATE peertalk clog)
endif()

# The classic Mac example
if(NOT PT_PLATFORM STREQUAL "POSIX" AND PEERTALK_BUILD_TESTS
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples")
    if(CMAKE_SYSTEM_NAME MATCHES "RetroCarbon")
        set(EXAMPLE_SIZE examples/classic/size-carbon.r)
    else()
        set(EXAMPLE_SIZE examples/classic/size.r)
    endif()
    add_application(peertalk_classic examples/classic/main.c ${EXAMPLE_SIZE})
    target_link_libraries(peertalk_classic PRIVATE peertalk clog)
endif()

# cmake --build <dir> --target health: function sizes (lizard), dead code
# (cppcheck) and clones of 10 lines or more (jscpd). Only when PeerTalk is the
# project, and it has its tests.
if(PT_PLATFORM STREQUAL "POSIX" AND CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    # complexity 15, 80 lines of code, 7 parameters; the exceptions are in the
    # whitelist. jscpd takes a share of all lines, renamed copies included. What
    # it finds in src is lines of one shape (the callback setters, a backend's
    # table of functions, fields set one by one), not one rule written twice.
    # The thresholds are a ratchet just above that share: lower them when it
    # drops.
    set(jscpd jscpd --min-lines 10 --ignore-identifiers --reporters console
              --formats-exts c:c,h)
    add_custom_target(health
        COMMAND lizard -C 15 -a 7 -T nloc=80 -W tools/lizard-whitelist.txt
                --warnings_only src include tests
        COMMAND cppcheck --quiet --error-exitcode=1 --enable=unusedFunction
                --check-level=exhaustive --suppress=staticFunction
                --suppress-xml=tools/cppcheck-unused.xml -Iinclude -Isrc/core src
        COMMAND ${jscpd} --threshold 2.0 src include
        COMMAND ${jscpd} --threshold 0.9 tests
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        VERBATIM)
endif()

# cmake --build <dir> --target mutants: mutation testing (tools/mutants.cmake)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    add_custom_target(mutants COMMAND ${CMAKE_COMMAND} -E env CLOG_DIR=$<TARGET_PROPERTY:clog,SOURCE_DIR>
                              ${CMAKE_COMMAND} -DBIN=${CMAKE_BINARY_DIR}/mutants -DMIN=80 -P tools/mutants.cmake
                      WORKING_DIRECTORY ${CMAKE_SOURCE_DIR} USES_TERMINAL)
endif()

# For a server that is several programs at once (include/peertalk_server.h):
# the same library with pt_server.c in place of pt_posix.c.
if(PT_PLATFORM STREQUAL "POSIX" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(peertalk_server STATIC EXCLUDE_FROM_ALL ${CORE_SOURCES}
        src/platform/posix/pt_server.c)
    target_include_directories(peertalk_server PUBLIC include)
    target_include_directories(peertalk_server PRIVATE src/core)
    target_compile_definitions(peertalk_server PRIVATE PT_PLATFORM_POSIX)
    set_target_properties(peertalk_server PROPERTIES C_STANDARD 90)
    target_compile_options(peertalk_server PRIVATE -Wall -Wextra
        -Wdeclaration-after-statement)
    target_compile_options(peertalk_server PRIVATE ${PT_OPTIMISE})
    target_link_libraries(peertalk_server PRIVATE clog)
endif()

# Test and demo applications (skip when used as a subdirectory)
# The release source package has no tests/ directory.
if(NOT PEERTALK_BUILD_TESTS OR NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    return()
endif()

# POSIX test executables
if(PT_PLATFORM STREQUAL "POSIX")
    # The tests drop answers on purpose; the pages and the examples do not.
    set(TEST_APPS test_fast test_reliable test_chat test_lifecycle test_multi test_mesh net_node)
    foreach(TEST_APP ${TEST_APPS})
        add_executable(${TEST_APP} tests/${TEST_APP}.c)
        target_include_directories(${TEST_APP} PRIVATE include tests)
        target_compile_definitions(${TEST_APP} PRIVATE ${PLATFORM_DEFINE})
        set_target_properties(${TEST_APP} PROPERTIES C_STANDARD 11)
        target_compile_options(${TEST_APP} PRIVATE -Wall -Wextra -Wno-unused-result -Wdeclaration-after-statement)
        target_link_libraries(${TEST_APP} PRIVATE peertalk clog)
    endforeach()

    # An object made against older headers must not link with this library.
    add_executable(mixed_versions EXCLUDE_FROM_ALL tests/mixed_versions.c)
    target_link_libraries(mixed_versions PRIVATE peertalk clog)
    add_test(NAME mixed_versions_do_not_link
             COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                     --target mixed_versions)
    set_tests_properties(mixed_versions_do_not_link PROPERTIES
                         # GNU ld's words, or Apple's.
                         PASS_REGULAR_EXPRESSION
                             "undefined reference.*PT_Init|\"_PT_Init\", referenced from")

    # White-box tests: their own build of the library, on ports of their own.
    add_executable(test_seam tests/test_seam.c ${CORE_SOURCES} ${PLATFORM_SOURCES})
    target_include_directories(test_seam PRIVATE include src/core tests)
    target_compile_definitions(test_seam PRIVATE ${PLATFORM_DEFINE})
    set_target_properties(test_seam PROPERTIES C_STANDARD 11)
    target_compile_options(test_seam PRIVATE -Wall -Wextra -Wno-unused-result
        -include ${CMAKE_CURRENT_SOURCE_DIR}/tests/seam_ports.h)
    target_link_libraries(test_seam PRIVATE clog ${CMAKE_DL_LIBS})

    # The POSIX backend, a system call at a time: it includes pt_posix.c.
    add_executable(test_posix tests/test_posix.c ${CORE_SOURCES})
    target_include_directories(test_posix PRIVATE include src/core)
    target_compile_definitions(test_posix PRIVATE ${PLATFORM_DEFINE})
    set_target_properties(test_posix PROPERTIES C_STANDARD 11)
    target_compile_options(test_posix PRIVATE -Wall -Wextra -Wno-unused-result
        -include ${CMAKE_CURRENT_SOURCE_DIR}/tests/seam_ports.h)
    target_link_libraries(test_posix PRIVATE clog)

    # The server (peertalk_server.h): it includes pt_server.c.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(test_server tests/test_server.c ${CORE_SOURCES})
        target_include_directories(test_server PRIVATE include src/core)
        target_compile_definitions(test_server PRIVATE ${PLATFORM_DEFINE})
        set_target_properties(test_server PROPERTIES C_STANDARD 11)
        target_compile_options(test_server PRIVATE -Wall -Wextra -Wno-unused-result
            -include ${CMAKE_CURRENT_SOURCE_DIR}/tests/seam_ports.h)
        target_link_libraries(test_server PRIVATE clog)
    endif()

    # The core on a pretend network (tests/sim): hours of eight machines in
    # simulated time (soak), and whatever a stranger can send (fuzz).
    option(PT_FUZZ "Let libFuzzer drive test_fuzz (clang)" OFF)
    foreach(SIM soak fuzz)
        add_executable(test_${SIM} tests/sim/${SIM}.c tests/sim/sim.c ${CORE_SOURCES})
        target_include_directories(test_${SIM} PRIVATE include src/core)
        target_compile_definitions(test_${SIM} PRIVATE ${PLATFORM_DEFINE})
        set_target_properties(test_${SIM} PROPERTIES C_STANDARD 11)
        target_compile_options(test_${SIM} PRIVATE -Wall -Wextra -Wno-unused-result)
        target_link_libraries(test_${SIM} PRIVATE clog)
    endforeach()
    if(PT_FUZZ)
        target_compile_definitions(test_fuzz PRIVATE PT_LIBFUZZER)
        target_compile_options(test_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
        target_link_options(test_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
    endif()

    # ctest: only when PeerTalk is the project.
    if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
        enable_testing()
        add_test(NAME test_seam COMMAND test_seam)
        # And on the hosts CI has: see the top of the interposers there.
        add_test(NAME test_seam_one_loopback COMMAND test_seam)
        set_tests_properties(test_seam_one_loopback
                             PROPERTIES ENVIRONMENT PT_SEAM_ONE_LOOPBACK=1)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            foreach(SECONDS 0 71582787)     # just started, about to wrap
                add_test(NAME test_seam_clock_${SECONDS} COMMAND test_seam)
                set_tests_properties(test_seam_clock_${SECONDS}
                                     PROPERTIES ENVIRONMENT PT_SEAM_CLOCK=${SECONDS})
            endforeach()
        endif()
        add_test(NAME test_posix COMMAND test_posix)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_test(NAME test_server COMMAND test_server)
        endif()
        # A callback of the wrong shape must not compile: passes on that error.
        add_library(old_callback OBJECT EXCLUDE_FROM_ALL
                    tests/must_not_compile/old_callback.c)
        target_include_directories(old_callback PRIVATE include)
        add_test(NAME old_callback_must_not_compile
                 COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                         --target old_callback)
        set_tests_properties(old_callback_must_not_compile PROPERTIES
            PASS_REGULAR_EXPRESSION "is not a function")
        # nor may a program drop the answer of a send without being told
        add_library(ignored_send OBJECT EXCLUDE_FROM_ALL
                    tests/must_not_compile/ignored_send.c)
        target_include_directories(ignored_send PRIVATE include)
        target_compile_options(ignored_send PRIVATE -Werror=unused-result)
        add_test(NAME ignored_send_must_not_compile
                 COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                         --target ignored_send)
        set_tests_properties(ignored_send_must_not_compile PROPERTIES
            PASS_REGULAR_EXPRESSION "unused.result")
        # The code a page shows compiles and understands the wire's bytes.
        add_custom_command(OUTPUT guide_code.h
            COMMAND ${CMAKE_COMMAND}
                    -DPAGE=${CMAKE_CURRENT_SOURCE_DIR}/docs/details.md
                    -DOUT=${CMAKE_BINARY_DIR}/guide_code.h
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/guide/extract.cmake
            DEPENDS docs/details.md tests/guide/extract.cmake)
        add_executable(test_guide tests/guide/guide.c guide_code.h)
        target_include_directories(test_guide PRIVATE include ${CMAKE_BINARY_DIR})
        # a guide's callbacks leave parameters unused, as a reader's would
        target_compile_options(test_guide PRIVATE -Wall -Wextra
                               -Wno-unused-parameter)
        target_link_libraries(test_guide PRIVATE peertalk clog)
        add_test(NAME guide COMMAND test_guide)
        # and so does the program on the front page, which only has to build
        add_custom_command(OUTPUT readme_code.c
            COMMAND ${CMAKE_COMMAND}
                    -DPAGE=${CMAKE_CURRENT_SOURCE_DIR}/README.md
                    -DOUT=${CMAKE_BINARY_DIR}/readme_code.c
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/guide/readme.cmake
            DEPENDS README.md tests/guide/readme.cmake)
        add_executable(readme_example ${CMAKE_BINARY_DIR}/readme_code.c)
        target_compile_options(readme_example PRIVATE -Wall -Wextra -Werror
                               -Wno-unused-parameter)
        target_compile_definitions(readme_example PRIVATE _DEFAULT_SOURCE)
        target_link_libraries(readme_example PRIVATE peertalk clog)
        add_test(NAME soak COMMAND test_soak 5)
        if(NOT PT_FUZZ)
            file(GLOB FUZZ_CASES ${CMAKE_CURRENT_SOURCE_DIR}/tests/sim/corpus/*)
            add_test(NAME fuzz COMMAND test_fuzz -n 1000 ${FUZZ_CASES})
        endif()
        add_test(NAME layers
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tools/check-layers.sh)
        add_test(NAME docs
                 COMMAND ${CMAKE_COMMAND} -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/docs.cmake)
        add_test(NAME m68k_flags
                 COMMAND ${CMAKE_COMMAND}
                         -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}
                         -DCLOG_DIR=$<TARGET_PROPERTY:clog,SOURCE_DIR>
                         -DCC=${CMAKE_C_COMPILER}
                         -DBIN=${CMAKE_BINARY_DIR}/m68k-flags
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/m68k_flags.cmake)
        # The classic backends against fake transports (Linux only).
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            # Two programs through tests/help/loopnet, which games use too.
            add_executable(test_loopnet tests/test_loopnet.c tests/help/loopnet.c)
            set_target_properties(test_loopnet PROPERTIES C_STANDARD 11)
            target_link_libraries(test_loopnet PRIVATE peertalk clog
                                  ${CMAKE_DL_LIBS})
            add_test(NAME loopnet COMMAND test_loopnet)
            # no mutation run: it waits seconds for the programs to meet, and
            # the other tests are what hold the code
            set_target_properties(test_loopnet PROPERTIES TEST_LAUNCHER "")
            add_subdirectory(tests/classic)
        endif()
    endif()

endif()

# Retro68 application targets (.bin output)
if(PT_PLATFORM STREQUAL "MACTCP" OR PT_PLATFORM STREQUAL "OT")
    if(CMAKE_SYSTEM_NAME MATCHES "RetroCarbon")
        set(TEST_SIZE tests/peertalk_size_carbon.r)
    else()
        set(TEST_SIZE tests/peertalk_size.r)
    endif()
    set(TEST_APPS test_fast test_reliable test_chat test_lifecycle test_multi test_mesh)
    foreach(TEST_APP ${TEST_APPS})
        add_application(${TEST_APP} tests/${TEST_APP}.c tests/status_window.c ${TEST_SIZE})
        target_compile_options(${TEST_APP} PRIVATE -Wno-unused-result)
        target_include_directories(${TEST_APP} PRIVATE include tests)
        target_compile_definitions(${TEST_APP} PRIVATE ${PLATFORM_DEFINE})
        target_link_libraries(${TEST_APP} PRIVATE peertalk clog)
    endforeach()

    # Minimal init-only test (PT_Init + PT_Shutdown, isolates SDK crashes)
    add_application(test_init_only tests/test_init_only.c ${TEST_SIZE})
    target_include_directories(test_init_only PRIVATE include tests)
    target_compile_definitions(test_init_only PRIVATE ${PLATFORM_DEFINE})
    target_link_libraries(test_init_only PRIVATE peertalk clog)

endif()
