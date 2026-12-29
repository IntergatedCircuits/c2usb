// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include "usb/df/stream/iso.hpp"
#include "usb/df/transfer.hpp"

namespace usb::df::stream
{
/// @brief  An OUT (host to device) isochronous stream. The owner is a derived class, which takes
///         the packets, and overrides @ref max_packet_size() for the alternate settings.
class iso_out : public iso
{
  protected:
    using iso::iso;

    /// @brief  Owner callback: takes the data of a service interval, in the USB dispatch context.
    ///         The buffer is reused once this returns.
    /// @param  data: empty if the host sent a ZLP, or the port got a transfer without data
    virtual void consume(const std::span<const uint8_t>& data) = 0;

  private:
    size_type serve(const std::span<uint8_t>& space, const transfer* completed) final
    {
        if (completed != nullptr)
        {
            consume(space.first(std::min<size_t>(completed->size(), space.size())));
        }
        return static_cast<size_type>(space.size());
    }
};

} // namespace usb::df::stream
