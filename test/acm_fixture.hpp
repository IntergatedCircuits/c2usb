// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <cstdint>
#include <span>
#include "usb/df/class/cdc_acm.hpp"
#include "usb/df/stream/bulk_out.hpp"
#include "usb/df/stream/byte_in.hpp"

namespace test
{
/// @brief  A CDC-ACM function with byte streams, as the Zephyr shell has.
class acm_serial final : public usb::df::cdc::acm::function
{
    // declared before the streams that are built on them
    alignas(std::uintptr_t) std::array<uint8_t, 128> tx_buffer_{};
    alignas(std::uintptr_t) std::array<uint8_t, 128> rx_buffer_{};

  public:
    class tx_stream final : public usb::df::stream::byte_in
    {
      public:
        explicit tx_stream(const std::span<uint8_t>& buffer)
            : usb::df::stream::byte_in(buffer, 2)
        {}
    };
    class rx_stream final : public usb::df::stream::bulk_out
    {
      public:
        explicit rx_stream(const std::span<uint8_t>& buffer)
            : usb::df::stream::bulk_out(buffer, 2)
        {}
    };

    acm_serial()
        : function(nullptr, rx, tx), tx(tx_buffer_), rx(rx_buffer_)
    {}

    tx_stream tx; // NOLINT(*-non-private-member-variables-in-classes)
    rx_stream rx; // NOLINT(*-non-private-member-variables-in-classes)
};
} // namespace test
