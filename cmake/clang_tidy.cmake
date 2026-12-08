# Runs clang-tidy on the C++ sources of a target while compiling them, with the c2usb/.clang-tidy
# configuration. Diagnostics are only reported for the c2usb sources and headers.
#
# Usable from the zephyr module and the mcux examples:
#   include(<c2usb>/cmake/clang_tidy.cmake)
#   c2usb_clang_tidy(<target> [COMPILER_FLAGS <flags>...])
# The target's sources are checked, COMPILER_FLAGS are the target/CPU flags that the compiler is
# invoked with (default: TOOLCHAIN_C_FLAGS of zephyr, CMAKE_CXX_FLAGS otherwise), they're used to
# query the gcc system include directories.
#
# Settings, taken from sysbuild, the CMake cache (-D<setting>=<value>) or the environment:
#   USE_CLANG_TIDY: not set: enabled for the c2usb examples and tests, if clang-tidy is found
#                   ON: enabled, clang-tidy is required
#                   OFF: disabled
#   CLANG_TIDY_WERROR: ON fails the build on clang-tidy findings
#
# The highest available clang-tidy version is used, unless C2USB_CLANG_TIDY_EXE is set. For the
# gcc toolchains clang-tidy 22 or later is required (--removed-arg).
include_guard(GLOBAL)

macro(_c2usb_get_setting name)
    if(TARGET zephyr_interface)
        zephyr_get(${name})
    elseif(NOT DEFINED ${name} AND DEFINED ENV{${name}})
        set(${name} "$ENV{${name}}")
    endif()
endmacro()

function(c2usb_clang_tidy target)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "" "COMPILER_FLAGS")
    get_filename_component(c2usb_root ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.. ABSOLUTE)

    if(NOT DEFINED arg_COMPILER_FLAGS)
        if(DEFINED TOOLCHAIN_C_FLAGS)
            set(arg_COMPILER_FLAGS ${TOOLCHAIN_C_FLAGS})
        else()
            separate_arguments(arg_COMPILER_FLAGS NATIVE_COMMAND "${CMAKE_CXX_FLAGS}")
        endif()
    endif()
    if(DEFINED APPLICATION_SOURCE_DIR)
        set(app_dir ${APPLICATION_SOURCE_DIR})
    else()
        set(app_dir ${CMAKE_SOURCE_DIR})
    endif()

    _c2usb_get_setting(USE_CLANG_TIDY)
    if(NOT DEFINED USE_CLANG_TIDY)
        # downstream applications opt in with USE_CLANG_TIDY=ON
        cmake_path(IS_PREFIX c2usb_root "${app_dir}" NORMALIZE in_repo)
        if(NOT in_repo)
            return()
        endif()
    elseif(NOT USE_CLANG_TIDY)
        return()
    endif()

    if(NOT C2USB_CLANG_TIDY_EXE)
        # pick the highest version among the versioned and the unversioned executables
        set(best_version 0)
        foreach(candidate_version RANGE 40 22 -1)
            list(APPEND candidate_names clang-tidy-${candidate_version})
        endforeach()
        list(APPEND candidate_names clang-tidy)
        foreach(name IN LISTS candidate_names)
            unset(candidate CACHE)
            find_program(candidate NAMES ${name})
            if(candidate)
                execute_process(COMMAND ${candidate} --version OUTPUT_VARIABLE version)
                string(REGEX MATCH "version ([0-9]+)" _ "${version}")
                if(CMAKE_MATCH_1 GREATER best_version)
                    set(best_version ${CMAKE_MATCH_1})
                    set(best_exe ${candidate})
                endif()
            endif()
        endforeach()
        unset(candidate CACHE)
        if(best_exe)
            set(C2USB_CLANG_TIDY_EXE ${best_exe} CACHE FILEPATH "clang-tidy executable of c2usb")
        endif()
    endif()
    if(C2USB_CLANG_TIDY_EXE)
        execute_process(COMMAND ${C2USB_CLANG_TIDY_EXE} --version OUTPUT_VARIABLE version)
        string(REGEX MATCH "version ([0-9]+)" _ "${version}")
        if(CMAKE_MATCH_1 VERSION_LESS 22)
            set(reason "${C2USB_CLANG_TIDY_EXE} is older than version 22")
        endif()
    else()
        set(reason "clang-tidy not found")
    endif()
    if(reason)
        if(USE_CLANG_TIDY)
            message(FATAL_ERROR "c2usb: USE_CLANG_TIDY is ON, but ${reason}")
        endif()
        message(WARNING "c2usb: clang-tidy checks disabled, ${reason}")
        return()
    endif()
    message(STATUS "c2usb: clang-tidy checks enabled (${C2USB_CLANG_TIDY_EXE})")

    string(REGEX REPLACE "([][+.*()^$?|\\\\{}])" "\\\\\\1" root_regex "${c2usb_root}")
    string(REGEX REPLACE "([][+.*()^$?|\\\\{}])" "\\\\\\1" build_regex "${CMAKE_BINARY_DIR}")
    set(command
        ${C2USB_CLANG_TIDY_EXE} --quiet
        --header-filter=^${root_regex}/
        # generated headers, e.g. zephyr/autoconf.h, when building inside the repository
        --exclude-header-filter=^${build_regex}/
        # the zephyr headers aren't c2usb code, nor are the macros expanded from them
        --extra-arg=--system-header-prefix=zephyr/
        # LOG_MODULE_REGISTER() declares its variable, then defines it in a section,
        # which clang warns about (gcc doesn't)
        --extra-arg=-Wno-section
    )
    _c2usb_get_setting(CLANG_TIDY_WERROR)
    if(CLANG_TIDY_WERROR)
        list(APPEND command --warnings-as-errors=*)
    endif()

    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # clang doesn't know the target and the libstdc++ (multilib) directories of gcc,
        # get them from the compiler
        execute_process(
            COMMAND ${CMAKE_CXX_COMPILER} ${arg_COMPILER_FLAGS} -xc++ -E -v -
            INPUT_FILE /dev/null OUTPUT_QUIET ERROR_VARIABLE compiler_output)
        string(REGEX MATCH "\nTarget: ([^\n]+)" _ "${compiler_output}")
        list(APPEND command --extra-arg=--target=${CMAKE_MATCH_1})
        string(REGEX MATCH "#include <...> search starts here:\n(.*)\nEnd of search list."
            _ "${compiler_output}")
        string(REPLACE "\n" ";" include_dirs "${CMAKE_MATCH_1}")
        foreach(dir IN LISTS include_dirs)
            string(STRIP "${dir}" dir)
            # outside zephyr the C library headers come from the toolchain too
            if(dir MATCHES "/c\\+\\+/" OR NOT TARGET zephyr_interface)
                list(APPEND command --extra-arg=-isystem${dir})
            endif()
        endforeach()

        list(APPEND command
            # gcc flags that clang rejects
            --removed-arg=-fconcepts-diagnostics-depth=20 # c2usb native tests
            --removed-arg=-fno-freestanding
            --removed-arg=-fno-printf-return-value
            --removed-arg=-fno-reorder-functions
            --removed-arg=-mfp16-format=ieee
            --removed-arg=-mapcs
            # gcc flags that clang ignores
            --extra-arg=-Wno-unknown-warning-option
            --extra-arg=-Wno-unused-command-line-argument
            --extra-arg=-Wno-ignored-optimization-argument
        )
    endif()
    set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${command}")

    # recheck the sources when the configuration changes
    get_target_property(sources ${target} SOURCES)
    get_target_property(source_dir ${target} SOURCE_DIR)
    list(TRANSFORM sources PREPEND "${source_dir}/" REGEX "^[^/]")
    set_property(SOURCE ${sources} TARGET_DIRECTORY ${target}
        APPEND PROPERTY OBJECT_DEPENDS ${c2usb_root}/.clang-tidy)
endfunction()
