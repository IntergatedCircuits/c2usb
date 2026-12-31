# Runs the lwIP adapter with the FreeRTOS POSIX port and lwIP, against a fake USB port.
enable_language(C)

# FreeRTOS and lwIP come from the SDK for the applications, only this test fetches them
CPMAddPackage(
    NAME freertos_kernel_src
    GITHUB_REPOSITORY FreeRTOS/FreeRTOS-Kernel
    GIT_TAG V11.2.0
    DOWNLOAD_ONLY YES
)
CPMAddPackage(
    NAME lwip_src
    GITHUB_REPOSITORY lwip-tcpip/lwip
    GIT_TAG STABLE-2_2_1_RELEASE
    DOWNLOAD_ONLY YES
)

set(POSIX_PORT ${freertos_kernel_src_SOURCE_DIR}/portable/ThirdParty/GCC/Posix)
add_library(freertos_kernel STATIC
    ${freertos_kernel_src_SOURCE_DIR}/event_groups.c
    ${freertos_kernel_src_SOURCE_DIR}/list.c
    ${freertos_kernel_src_SOURCE_DIR}/queue.c
    ${freertos_kernel_src_SOURCE_DIR}/tasks.c
    ${freertos_kernel_src_SOURCE_DIR}/timers.c
    ${freertos_kernel_src_SOURCE_DIR}/portable/MemMang/heap_3.c
    ${POSIX_PORT}/port.c
    ${POSIX_PORT}/utils/wait_for_event.c
)
target_include_directories(freertos_kernel SYSTEM PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/config
    ${freertos_kernel_src_SOURCE_DIR}/include
    ${POSIX_PORT}
    ${POSIX_PORT}/utils
)
target_link_libraries(freertos_kernel PUBLIC Threads::Threads)

# the freertos group of the manifest, that c2usb skips
manifest_deps_add(
    MANIFEST    ${PROJECT_SOURCE_DIR}/west.yml
    PROVIDED    hid-rp etl magic_enum
    SKIP_GROUPS zephyr
)

set(LWIP_DIR ${lwip_src_SOURCE_DIR})
include(${LWIP_DIR}/src/Filelists.cmake)
add_library(lwip_test STATIC
    ${lwipcore_SRCS}
    ${lwipcore4_SRCS}
    ${lwipapi_SRCS}
    ${LWIP_DIR}/src/netif/ethernet.c
    ${LWIP_DIR}/contrib/ports/freertos/sys_arch.c
)
target_include_directories(lwip_test SYSTEM PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/config
    ${LWIP_DIR}/src/include
    ${LWIP_DIR}/contrib/ports/freertos/include
    ${LWIP_DIR}/contrib/ports/unix/port/include
)
target_link_libraries(lwip_test PUBLIC freertos_kernel)

add_executable(${PROJECT_NAME}-lwip-test
    ncm_netif.test.cpp
    ${PROJECT_SOURCE_DIR}/${PROJECT_NAME}/usb/df/vendor/lwip/ncm_netif.cpp
)
target_include_directories(${PROJECT_NAME}-lwip-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_definitions(${PROJECT_NAME}-lwip-test PRIVATE
    CONFIG_C2USB_LWIP_NCM_NETIF_TX_TIMEOUT_MS=300
)
set_target_properties(freertos-mcpp PROPERTIES SYSTEM ON)
target_link_libraries(${PROJECT_NAME}-lwip-test PRIVATE
    ${PROJECT_NAME} ut freertos-mcpp lwip_test)

add_test(NAME ${PROJECT_NAME}-lwip-test COMMAND ${PROJECT_NAME}-lwip-test)
set_tests_properties(${PROJECT_NAME}-lwip-test PROPERTIES TIMEOUT 60)
