# The mcux_mac in Zephyr applications: the MCUX USB device controller driver comes from hal_nxp,
# configured by usb_device_config.h, with the Zephyr glue of mcux_usb_zephyr.c, see Kconfig.
if(CONFIG_C2USB_MCUX_MAC)
    set(mcux_sdk_dir ${ZEPHYR_HAL_NXP_MODULE_DIR}/mcux/mcux-sdk-ng)
    cmake_path(SET mcux_mac_dir NORMALIZE ${CMAKE_CURRENT_LIST_DIR}/../../../c2usb/usb/df/vendor/nxp)
    set(mcux_usb_includes
        # the driver configuration (usb_device_config.h)
        ${CMAKE_CURRENT_LIST_DIR}
        ${mcux_sdk_dir}/middleware/usb/include
        ${mcux_sdk_dir}/middleware/usb/device
        ${mcux_sdk_dir}/components/osa
        ${mcux_sdk_dir}/components/osa/config
        ${mcux_sdk_dir}/components/lists
    )
    # the controller, as usb_device_config.h selects it
    if(CONFIG_DT_HAS_NXP_KINETIS_USBD_ENABLED)
        set(driver_name usb_device_khci.c)
        set(driver_extra_sources)
    else()
        set(driver_name usb_device_ehci.c)
        # USB_EhciPhyInit(), called by mcux_usb_zephyr.c
        set(driver_extra_sources ${mcux_sdk_dir}/middleware/usb/phy/usb_phy.c)
        list(APPEND mcux_usb_includes ${mcux_sdk_dir}/middleware/usb/phy)
    endif()

    target_sources(c2usb PRIVATE ${mcux_mac_dir}/mcux_mac.cpp)
    # mcux_mac.hpp includes usb_device_config.h
    target_include_directories(c2usb PUBLIC ${mcux_usb_includes})

    # The driver times the remote wakeup signaling with the hwTick of the SDK's device
    # handle, which the mcux_mac doesn't have, so it would wait forever. As
    # patches/usb/0001-use-SDK-delay-for-wakeup.patch does for MCUX SDK builds, a fixed
    # delay replaces it, in a copy of the driver.
    set(driver_src ${mcux_sdk_dir}/middleware/usb/device/${driver_name})
    set(driver_copy ${CMAKE_CURRENT_BINARY_DIR}/${driver_name})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${driver_src})
    file(READ ${driver_src} driver_content)
    string(REGEX REPLACE
        "startTick = deviceHandle->hwTick;[ \t\r\n]*while \\(\\(deviceHandle->hwTick - startTick\\) < 10U\\)[ \t\r\n]*{[ \t\r\n]*__NOP\\(\\);[ \t\r\n]*}"
        "(void)deviceHandle; startTick = 0U; (void)startTick; k_busy_wait(3000U); /* c2usb */"
        driver_patched "${driver_content}")
    if(driver_patched STREQUAL driver_content)
        message(FATAL_ERROR "c2usb: the remote wakeup delay of ${driver_src} can't be replaced")
    endif()
    file(WRITE ${driver_copy}.tmp "${driver_patched}")
    file(COPY_FILE ${driver_copy}.tmp ${driver_copy} ONLY_IF_DIFFERENT)

    # the SDK's C sources in their own library, out of the c2usb clang-tidy checks
    zephyr_library_named(c2usb_mcux_usb)
    zephyr_library_sources(
        mcux_usb_zephyr.c
        ${driver_copy}
        ${driver_extra_sources}
    )
    zephyr_library_include_directories(${mcux_usb_includes})
endif()
