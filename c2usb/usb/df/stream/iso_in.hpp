// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <cstdint>
#include <span>
#include "usb/df/stream/iso.hpp"
#include "usb/df/transfer.hpp"

namespace usb::df::stream
{
/// @brief  An IN (device to host) isochronous stream. The owner is a derived class, which supplies
///         the packets, and overrides @ref max_packet_size() for the alternate settings.
class iso_in : public iso
{
  protected:
    using iso::iso;

    /// @brief  Owner callback: writes the data of a service interval, 2 intervals ahead. In the
    ///         USB dispatch context, @ref BUFFERS times when the endpoint is opened, then once for
    ///         each completed transfer. A cancelled packet is sent again by @ref resume().
    /// @param  space: as large as the payload limit of the alternate setting
    /// @return the size of the data, which is cut to the space; 0 sends a ZLP
    virtual size_type fill(const std::span<uint8_t>& space) = 0;

  private:
    size_type serve(const std::span<uint8_t>& space,
                    [[maybe_unused]] const transfer* completed) final
    {
        return std::min(fill(space), static_cast<size_type>(space.size()));
    }
};

} // namespace usb::df::stream
