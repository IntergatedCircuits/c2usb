// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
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
///         are rejected on a streamed endpoint; the stream keeps its own in-flight count instead.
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
    /// @param  alt_setting: the alternate setting that the endpoint is opened in
    virtual void attach(mac& m, ep_handle eph, uint8_t alt_setting) = 0;

    /// @brief  The endpoint is closed and disabled. Its transfers' cancellations have reached
    ///         @ref complete() by now, except on ports whose driver reports them later, those are
    ///         dropped.
    ///         A concurrent @ref submit() that passed its checks before the close either fails to
    ///         enqueue, or, if the endpoint is reopened meanwhile, completes on the reopened one.
    virtual void detach() = 0;

    /// @brief  A transfer of the endpoint completed or was cancelled (@ref mac::ep_cancel(),
    ///         a halt, @ref mac::ep_close()). The stream may submit from here.
    ///
    ///         The MAC drops the transfers of a previous configuration. Within a configuration,
    ///         completions are routed by endpoint address, to the stream that is attached to it
    ///         **now**. So after a close and reopen (e.g. a change of alternate setting), a late
    ///         transfer of the earlier opening reaches the current stream, which may be the same
    ///         object. The stream must tell it apart, by the transfer's data pointer and a session
    ///         count that @ref detach() advances.
    virtual void complete(const transfer& t) = 0;

    /// @brief  Tells whether a transfer is in flight, or about to be enqueued (which may still
    ///         fail): the streamed counterpart of the busy flag. Called from any context.
    [[nodiscard]] virtual bool in_flight() const = 0;

    /// @brief  The `wMaxPacketSize` of an alternate setting, with its mult bits, used for both the
    ///         descriptor and enabling the endpoint. Neither part may exceed the element's, which
    ///         holds the largest of all settings at that speed.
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

    /// @brief  Submits a transfer on the attached endpoint, from any thread. The stream claims it
    ///         in its in-flight count first, and releases the claim if this fails.
    ///         When racing with @ref mac::ep_close(), either this fails, or the close cancels the
    ///         transfer (reported to @ref complete()).
    /// @param  m: the MAC that @ref attach() passed
    /// @param  xfer: the transfer, with the handle that @ref attach() passed
    /// @return connection_reset if the endpoint is closed or closing, or the handle is outdated;
    ///         operation_not_permitted if the endpoint isn't streamed;
    ///         otherwise the port's result.
    static result submit(mac& m, const transfer& xfer) { return m.ep_submit(xfer, true); }
};

} // namespace usb::df::stream
