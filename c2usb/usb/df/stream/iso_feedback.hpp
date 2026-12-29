// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include "c2usb.hpp"
#include "usb/base.hpp"
#include "usb/df/stream/iso.hpp"
#include "usb/df/stream/iso_in.hpp"
#include "usb/standard/descriptors.hpp"

namespace usb::df::stream
{
/// @brief  The explicit feedback endpoint of an asynchronous OUT stream (USB 2.0 5.12.4.2): sends
///         the latest @ref set() value in each service interval, without involving the function.
///         Measuring the rate is up to the owner.
///
///         The endpoint's packet size selects the format, see @ref packet_size(), so the same
///         stream can be in several configurations with different sizes.
class iso_feedback final : public iso_in
{
  public:
    /// @brief  Samples per (micro)frame, in 16.16 format at any speed.
    using value_type = uint32_t;

    iso_feedback()
        : iso_in(buffers_)
    {}

    /// @brief  Sets the value to send, from any context. It's sent up to 2 intervals late, as the
    ///         queued packets keep theirs. Until the first call, or if 0, ZLPs are sent.
    void set(value_type value) { value_.store(value, std::memory_order_relaxed); }
    [[nodiscard]] value_type get() const { return value_.load(std::memory_order_relaxed); }

    /// @return the value of an exact @p sample_rate in Hz, to start with
    [[nodiscard]] static constexpr value_type nominal(uint32_t sample_rate, usb::speed speed)
    {
        const uint32_t frame_rate = (speed == usb::speed::HIGH) ? 8000 : 1000;
        return static_cast<value_type>(((uint64_t{sample_rate} << 16U) + (frame_rate / 2)) /
                                       frame_rate);
    }

    /// @param  windows: for a configuration that only Windows gets (see
    ///         @ref microsoft::alternate_enumeration). Its UAC2 driver needs 16.16 at FS as well,
    ///         which violates the specification.
    /// @return 3 for 10.14 format (FS), 4 for 16.16 (HS)
    [[nodiscard]] static constexpr uint16_t packet_size(usb::speed speed, bool windows = false)
    {
        return ((speed == usb::speed::HIGH) or windows) ? 4 : 3;
    }

    /// @brief  The descriptor to create the @ref config::endpoint with.
    /// @param  interval: the service interval is 2^(interval-1) (micro)frames
    [[nodiscard]] static constexpr standard::descriptor::endpoint
    descriptor(usb::endpoint::address addr, usb::speed speed, uint8_t interval = 1,
               bool windows = false)
    {
        assert(addr.direction() == direction::IN);
        return standard::descriptor::endpoint::isochronous(
            addr, packet_size(speed, windows), usb::endpoint::isochronous::sync::NONE,
            usb::endpoint::isochronous::usage::FEEDBACK, interval);
    }

  private:
    static constexpr size_t MAX_PACKET_SIZE = 4;

    size_type fill(const std::span<uint8_t>& space) override
    {
        assert((space.size() == 3) or (space.size() == 4));
        auto value = get();
        if (value == 0)
        {
            return 0;
        }
        if (space.size() == 3)
        {
            value >>= 2U; // 10.14
        }
        for (auto& byte : space)
        {
            byte = static_cast<uint8_t>(value);
            value >>= 8U;
        }
        return static_cast<size_type>(space.size());
    }
    [[nodiscard]] iso_attributes
    iso_attributes_of([[maybe_unused]] uint8_t alt_setting) const override
    {
        return {
            .sync = usb::endpoint::isochronous::sync::NONE,
            .usage = usb::endpoint::isochronous::usage::FEEDBACK,
        };
    }

    // the base only takes its address at construction
    C2USB_USB_TRANSFER_ALIGN(uint8_t, buffers_)[memory_size(MAX_PACKET_SIZE)] {};
    std::atomic<value_type> value_;
};

} // namespace usb::df::stream
