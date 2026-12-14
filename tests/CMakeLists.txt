# The test suites (MSGA_BUILD_TESTS=ON, added from the root CMakeLists.txt).
# One directory per module under ../src, each defining its own ctest tests;
# support/ holds what several of them share. Everything a test reads from
# disk is in assets/ (MSGA_TEST_ASSETS): the fake workspace's fixture.json,
# its pictures, GIFs and files, and the SVG fixtures.
#
# plat's own tests (plat/) belong to its standalone build (cmake -S src/plat),
# which adds that directory itself; the app build leaves them out.
get_filename_component(MSGA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
find_package(Python3 COMPONENTS Interpreter QUIET)

# ── Shared ──────────────────────────────────────────────────────────────────
# The harness: TEST/CHECK/REQUIRE and the portable helpers (support/test.h).
add_library(msga_test STATIC support/test.cpp support/linux_threads.cpp)
target_include_directories(msga_test PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(msga_test PUBLIC msga_base msga_flags)
# MSGA_TEST_LINES=<label>: a line per case on stdout ("ok <name>" / "FAIL
# <name>: <check>") and "<label>: N passed, M failed" at the end — for a
# runner whose output is only a log (scripts/build-peos-basetests.sh).
set(MSGA_TEST_LINES "" CACHE STRING "Label of per-case result lines (empty: off)")
if(MSGA_TEST_LINES)
    target_compile_definitions(msga_test PRIVATE MSGA_TEST_LINES="${MSGA_TEST_LINES}")
endif()

if(Python3_FOUND)
    add_test(NAME fork_bundle_metadata
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/workflows/test_bundle_metadata.py)
    add_test(NAME dependency_license_inventory
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/workflows/test_dependency_licenses.py)
endif()

# msga_add_test(<name> COMMAND <exe> [suite] [group] [TZ] [HOME <dir>]
#               [ENV <var=value>...] [LABELS <label>...] [COST <seconds>])
# One ctest test, on plat's headless backend. TZ pins a zone, so "local
# time" is the same anywhere; HOME gives the test a throwaway home <dir>
# with the XDG folders under it, so it never touches the user's settings or
# caches. Without one, runAll makes a temporary home of its own (deleted at
# exit); a <dir> must have "test-home" in its name for runAll to keep it
# (support/test.cpp).
# COST seeds CTest's long-first scheduler. CI starts with a fresh build tree,
# so learned test timings do not persist between workflow runs.
function(msga_add_test name)
    cmake_parse_arguments(PARSE_ARGV 1 arg "TZ" "HOME;COST" "COMMAND;ENV;LABELS")
    set(env "PLAT_BACKEND=headless")
    if(arg_TZ)
        list(APPEND env "TZ=Europe/Stockholm")
    endif()
    if(arg_HOME)
        if(NOT arg_HOME MATCHES "test-home")
            message(FATAL_ERROR "msga_add_test(${name}): HOME ${arg_HOME} has no \"test-home\"")
        endif()
        list(APPEND env "HOME=${arg_HOME}" "XDG_CONFIG_HOME=${arg_HOME}/.config"
            "XDG_CACHE_HOME=${arg_HOME}/.cache" "XDG_DATA_HOME=${arg_HOME}/.local/share"
            "XDG_STATE_HOME=${arg_HOME}/.local/state")
    endif()
    list(APPEND env ${arg_ENV})
    add_test(NAME ${name} COMMAND ${arg_COMMAND})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${env}")
    if(NOT arg_COST STREQUAL "")
        set_tests_properties(${name} PROPERTIES COST "${arg_COST}")
    endif()
    if(arg_LABELS)
        set_tests_properties(${name} PROPERTIES LABELS "${arg_LABELS}")
    endif()
endfunction()

# A fake AI server (support/fake_llm.py) for any suite that needs answers:
# the llm tests, and the messages/settings/shell screens'. POSIX only.
if(TARGET msga_app_llm)
    add_library(msga_llm_testkit STATIC support/fake_llm_server.cpp)
    target_link_libraries(msga_llm_testkit PUBLIC msga_app_llm msga_test)
    target_compile_definitions(msga_llm_testkit PRIVATE
        FAKE_LLM_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/support/fake_llm.py")
endif()

# ── Suites, bottom-up ───────────────────────────────────────────────────────
foreach(dir base net gfx text ui app)
    if(TARGET msga_${dir} OR (dir STREQUAL "app" AND TARGET msga_app_core))
        add_subdirectory(${dir})
    endif()
endforeach()

# ── The port build's system symbols ─────────────────────────────────────────
# A port build (MSGA_PLATFORM=port) asks the system for nothing outside the
# port contract but ISO C, the C++ runtime and the compiler's runtime
# (scripts/port-symbol-audit.sh, scripts/port-allow-iso.txt): the link of msga
# as Ninja wrote it, after the build.
if(MSGA_PORT AND CMAKE_GENERATOR MATCHES "Ninja" AND TARGET msga)
    add_test(NAME port_symbol_audit
        COMMAND bash ${MSGA_ROOT}/scripts/port-symbol-audit.sh ${CMAKE_BINARY_DIR}
                ${MSGA_ROOT}/scripts/port-allow-iso.txt)
    set_tests_properties(port_symbol_audit PROPERTIES LABELS port)
endif()

# ── The PEOS C library ABI snapshot ─────────────────────────────────────────
# src/plat/peos-c-abi is vendored byte-for-byte from personal-os's SDK and
# carries its own SHA-256 manifest (scripts/peos-c-abi.sh check): keep it
# honest even though the fork's normal builds never compile against it.
find_program(MSGA_BASH NAMES bash)
if(MSGA_BASH AND EXISTS "${MSGA_ROOT}/scripts/peos-c-abi.sh")
    add_test(NAME peos_c_abi_snapshot
        COMMAND ${MSGA_BASH} ${MSGA_ROOT}/scripts/peos-c-abi.sh check
                ${MSGA_ROOT}/src/plat/peos-c-abi)
endif()
