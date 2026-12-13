if(CONFIG_C2USB)
    set(C2USB_SDK_PROVIDED_DEPENDENCIES hid-rp)
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../c2usb c2usb)
    # The SDK toolchain forces the compilers, so CMake knows no compile features, and any
    # target_compile_features() requirement fails at generate time. The SDK sets the
    # language standard by flags anyway.
    if(TARGET magic_enum)
        set_property(TARGET magic_enum PROPERTY INTERFACE_COMPILE_FEATURES "")
    endif()

    target_link_libraries(${MCUX_SDK_PROJECT_NAME} PRIVATE c2usb)
    target_compile_options(c2usb PRIVATE
        -Wall
        -Wextra
        -Woverflow
        -Wno-unused-parameter
        -Wno-type-limits
        -Wlogical-op
        -Wrestrict
        -Wnull-dereference
        -Wshadow
    )
    add_subdirectory(../c2usb/usb/df/vendor/lwip c2usb/usb/df/vendor/lwip)
    add_subdirectory(../c2usb/usb/df/vendor/nxp c2usb/usb/df/vendor/nxp)

    include(${CMAKE_CURRENT_LIST_DIR}/../cmake/clang_tidy.cmake)
    # the CPU flags are target options in the SDK, they select the toolchain's multilib directories
    get_target_property(options ${MCUX_SDK_PROJECT_NAME} COMPILE_OPTIONS)
    list(FILTER options INCLUDE REGEX "^-m(cpu|arch|float-abi|fpu|thumb)")
    c2usb_clang_tidy(c2usb COMPILER_FLAGS ${options})
endif()
