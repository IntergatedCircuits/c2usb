#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include <zephyr/net_buf.h>

#include <usb/class/cdc.hpp>
#include <usb_host.hpp>

namespace c2usb::device_virtual
{
bool configure_cdc_shell(usb::test::device* dev);
bool configure_cdc_interface(usb::test::device* dev, uint8_t interface_index);
bool set_cdc_line_state(usb::test::device* dev, uint8_t interface_index, bool dtr);
int send_bulk(usb::test::device* dev, std::span<const uint8_t> data);
int send_text(usb::test::device* dev, std::string_view text);
size_t count_text(std::span<const uint8_t> bytes, std::string_view text);
bool read_until(usb::test::device* dev, std::span<uint8_t> output, size_t& output_size,
                std::span<const uint8_t> expected, size_t marker_count, std::string_view marker,
                uint8_t endpoint = 0x81);

/// @brief  Takes free buffers of the device's UDC buffer pool, so that the device's transfers
///         fail with -ENOMEM, as when the pool is exhausted for a while.
/// @return the number of buffers taken: all of the free ones if less than @p held.size()
size_t take_udc_buffers(std::span<net_buf*> held);
/// @brief  Gives back the buffers taken by @ref take_udc_buffers().
void give_udc_buffers(std::span<net_buf*> held);
} // namespace c2usb::device_virtual
