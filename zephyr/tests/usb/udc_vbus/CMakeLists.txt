cmake_minimum_required(VERSION 3.20.0)
# the board overlays are shared with the other USB tests (boards links to ../common/boards),
# and a board overlay disables app.overlay, so the VBUS GPIO is added as an extra overlay
list(APPEND EXTRA_DTC_OVERLAY_FILE ${CMAKE_CURRENT_LIST_DIR}/vbus.overlay)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(c2usb_usb_udc_vbus)

target_sources(app PRIVATE src/main.c)
