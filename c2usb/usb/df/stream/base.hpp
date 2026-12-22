// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include "c2usb.hpp"
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/transfer.hpp"

namespace usb::df::stream
{
/// @brief  The abstract interface between the MAC and an endpoint stream: an engine that is
///         the only user of its endpoint while that is open. The stream variant of
///         @ref config::endpoint binds it to the endpoint. The USB dispatch context calls:
///         1. @ref attach() from @ref function::open_stream(), once the endpoint is open;
///         2. @ref complete() for each completed or cancelled transfer, instead of the
///            function's `ep_callback()`;
///         3. @ref detach() from @ref function::close_stream(), once the endpoint is disabled.
///
///         The MAC's busy flag only covers direct transfers (`ep_send()` / `ep_receive()`), which
///         must not be used on a streamed endpoint; the stream keeps its own in-flight count
///         instead.
///
///         Link-time rule: the MAC and its ports only reference this interface, so an engine is
///         only linked into the images that construct its streams.
class base : public c2usb::interface
{
  public:
    using iso_attributes = config::endpoint::iso_attributes;

    /// @brief  The endpoint is open, the stream may submit from here on.
    /// @param  m: the MAC to @ref submit() to
    /// @param  eph: the endpoint's handle, valid until @ref detach()
    /// @param  ep: the endpoint's element in the active configuration
    /// @param  alt_setting: the alternate setting that the endpoint is opened in
    virtual void attach(mac& m, ep_handle eph, const config::endpoint& ep, uint8_t alt_setting) = 0;

    /// @brief  The endpoint is closed and disabled. Its cancellations have reached @ref complete()
    ///         by now, except from drivers that report them late (Zephyr's MCUX UDC drivers).
    virtual void detach() = 0;

    /// @brief  A transfer of the endpoint completed or was cancelled. The stream may submit from
    ///         here.
    ///
    ///         The MAC drops the transfers of a previous configuration, but within one, a late
    ///         report may arrive while the endpoint is closed, or reopened. The stream must match
    ///         it to its own record of what is in flight, by the data pointer.
    virtual void complete(const transfer& t) = 0;

    /// @brief  Tells whether a transfer is in flight, or about to be enqueued (which may still
    ///         fail): the streamed counterpart of the busy flag. Called from any context.
    [[nodiscard]] virtual bool in_flight() const = 0;

    /// @brief  Called on SOF in the USB dispatch context, while the endpoint is open, if the
    ///         function forwards it with @ref function::forward_sof().
    /// @param  ticks: as in @ref function::sof_callback()
    virtual void sof_callback([[maybe_unused]] uint32_t ticks) {}

    /// @brief  The `wMaxPacketSize` of an alternate setting, with its mult bits. Neither part may
    ///         exceed the element's.
    [[nodiscard]] virtual uint16_t max_packet_size(const config::endpoint& ep,
                                                   [[maybe_unused]] uint8_t alt_setting) const
    {
        return ep.max_packet_size();
    }

    /// @brief  The isochronous synchronization and usage types of an alternate setting, for its
    ///         descriptor, ignored for bulk endpoints.
    [[nodiscard]] virtual iso_attributes
    iso_attributes_of([[maybe_unused]] uint8_t alt_setting) const
    {
        return {};
    }

  protected:
    constexpr base() = default;

    /// @brief  Checks the memory that a stream divides into @p count equal transfer buffers. With a
    ///         data cache none of them may share a cache line with another one, or anything else.
    /// @return the size of a buffer
    [[nodiscard]] static transfer::size_type divide(const std::span<uint8_t>& memory, size_t count)
    {
        assert(count > 0);
        const size_t size = memory.size() / count;
        assert((size > 0) and (size <= std::numeric_limits<transfer::size_type>::max()));
        // NOLINTNEXTLINE(*-reinterpret-cast)
        assert(
            ((reinterpret_cast<uintptr_t>(memory.data()) % c2usb::USB_TRANSFER_ALIGNMENT) == 0) and
            "the memory must be USB transfer aligned, see C2USB_USB_TRANSFER_ALIGN()");
        assert(((size % c2usb::USB_TRANSFER_ALIGNMENT) == 0) and
               "each buffer must be a multiple of the USB transfer alignment");
        return static_cast<transfer::size_type>(size);
    }

    /// @brief  Submits a transfer on the attached endpoint, from any thread. When racing with
    ///         @ref mac::ep_close(), either this fails, or the close cancels the transfer.
    /// @return connection_reset if the endpoint is closed or closing, or the handle is outdated;
    ///         otherwise the port's result
    static result submit(mac& m, const transfer& xfer) { return m.ep_submit(xfer, true); }
    /// @brief  The same as @ref submit(), only from @ref complete(): it's faster, as it needs no
    ///         atomic section in the USB dispatch context.
    static result submit_next(mac& m, const transfer& xfer)
    {
        return m.ep_submit_dispatched(xfer, true);
    }

    /// @brief  Tells whether the endpoint is open. During the close it isn't, so a cancellation
    ///         that is reported then can be told apart.
    [[nodiscard]] static bool is_open(const mac& m, ep_handle eph)
    {
        return m.ep_handle_current(eph) and m.ep_is_open(mac::ep_handle_to_address(eph));
    }
};

} // namespace usb::df::stream
