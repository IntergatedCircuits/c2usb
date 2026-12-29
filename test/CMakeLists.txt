CPMAddPackage("gh:boost-ext/ut@2.3.1")
include(CTest)

add_executable(${PROJECT_NAME}-test)
target_sources(${PROJECT_NAME}-test
    PRIVATE
        main.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/raw_to_hex_string.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/reference_array_view.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/bluetooth/hid_over_gatt_sci.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/class/cdc_ncm_ntb.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/df/class/cdc_ncm.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/df/config.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/df/function.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/df/mac.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/df/stream/bulk.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/df/stream/iso.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/df/stream/iso_feedback.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/df/vendor/iso_loopback.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/speeds.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/standard/descriptor_set.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/standard/descriptors.test.cpp
        ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/version.test.cpp
)
target_include_directories(${PROJECT_NAME}-test
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)
find_package(Threads REQUIRED)
target_link_libraries(${PROJECT_NAME}-test
    PRIVATE
        ${PROJECT_NAME}
        ut
        Threads::Threads
)
add_test(NAME ${PROJECT_NAME}-test COMMAND ${PROJECT_NAME}-test)

# FreeRTOS's POSIX port
option(C2USB_LWIP_TEST "c2usb: test the lwIP adapter, fetches FreeRTOS and lwIP" ${UNIX})
if(C2USB_LWIP_TEST)
    add_subdirectory(lwip)
endif()

# https://gcc.gnu.org/onlinedocs/gcc/Warning-Options.html
# https://embeddedartistry.com/blog/2023/09/20/leveraging-your-toolchain-to-improve-security/
target_link_options(${PROJECT_NAME}
    PUBLIC
        #-fsanitize=address
        -fsanitize=signed-integer-overflow
        -fsanitize=bounds
)
target_compile_options(${PROJECT_NAME}
    PUBLIC
        -ftrivial-auto-var-init=pattern
        -fstack-protector-all
        #-fsanitize=address
        -fno-omit-frame-pointer
        #-fsanitize=undefined
        -fsanitize=signed-integer-overflow
        -fsanitize=bounds
        -Wall
        -Wextra
        -Werror
        -Wformat=2
        -Wsign-conversion
        -Wuninitialized
        -Wcast-qual
        -Wshadow
        -Wnull-dereference
        -Wimplicit-fallthrough
        -Wfloat-equal
        -Wstack-protector
        $<$<CXX_COMPILER_ID:GNU>:
            -fconcepts-diagnostics-depth=20
            #-fanalyzer
            -Wshift-overflow=2
            -Warray-bounds=2
            -Wstringop-overflow=4
            -Wuse-after-free=3
            -Wformat-overflow=2
            -Wformat-truncation=2
            -Wformat-signedness
            -Wlogical-op
            -Wrestrict
            -Wduplicated-cond
            -Wduplicated-branches
            #-Wswitch-default
            -Wcast-align=strict
        >
        $<$<CXX_COMPILER_ID:Clang>:
            -Wshift-sign-overflow
            -Warray-bounds-pointer-arithmetic
            -Wformat-type-confusion
            -Wcast-align
            -Wconditional-uninitialized
            -Wloop-analysis
            -Wtautological-constant-in-range-compare
            -Wcomma
            -Wassign-enum
            -Wunreachable-code-aggressive
        >
)

include(${PROJECT_SOURCE_DIR}/cmake/clang_tidy.cmake)
c2usb_clang_tidy(${PROJECT_NAME})
