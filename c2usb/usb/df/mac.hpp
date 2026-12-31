// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <cassert>
#include <cstdint>
#include "usb/df/config.hpp"
#include "usb/df/ep_flags.hpp"
#include "usb/df/message.hpp"
#include "usb/speeds.hpp"
#include "usb/standard/descriptors.hpp"
#include "usb/standard/requests.hpp"

namespace usb::df
{
class device;
namespace stream
{
class base;
}
class transfer;

/// @brief  The mac class serves as the USB device's Media Access Controller,
///         allowing access to bus resources.
///         It is a @ref message_target itself, to apply SET_ADDRESS and TEST_MODE
///         after their status stage.
///
///         The USB dispatch context is where the stack processes bus events, control requests and
///         transfer completions, one at a time, each run to completion (ep_close() reports the
///         cancellation nested in it). The port provides it: the c2usb thread on Zephyr, the USB
///         ISR on MCUX.
///
///         The data endpoint calls follow one protocol on every port, implemented here,
///         on top of the port's hooks (ep_enable(), ep_disable(), ep_enqueue(), ep_dequeue(),
///         ep_halt(), and the atomic section of begin_atomic() and end_atomic()):
///         - The endpoints are opened and closed in the USB dispatch context only. ep_open()
///           sets the endpoint's open flag after the port enabled it, ep_close() clears it before
///           the port disables it.
///         - ep_send() and ep_receive() may be called from any thread. They claim the endpoint's
///           busy flag first: one transfer per endpoint. Then, in the atomic section, they check
///           that the endpoint is open and that the handle is current (and assert that the
///           endpoint isn't streamed), and enqueue. A failure after the claim releases it. As the
///           claim comes before the open check, and the close clears the open flag before it
///           disables the endpoint, a sender that passed the check has its enqueue fail on the
///           disabled endpoint, or its transfer is cancelled by the close.
///         - ep_cancel() and ep_change_stall() may be called from any thread. They check the
///           handle's generation and call the port in the atomic section.
///         - The port reports a completion with ep_transfer_complete(), which releases the claim
///           before the function's callback, so the callback may submit the next transfer.
///
///         An endpoint whose config element is the stream variant is served by its @ref
///         stream::base instead of the function, for as long as it's open:
///         - It's opened with ep_open(), as any other, with the stream's descriptor; then the
///           caller attaches the stream (@ref function::open_stream()). The stream may submit
///           from attach() on, as the endpoint is open by then; nothing else can submit on it in
///           between, as direct transfers are rejected on it, and the stream has no handle yet.
///         - It's closed with ep_close(), as any other, which marks it closed and disables it (its
///           cancellations reach the stream, which is still attached); then the caller detaches
///           the stream (@ref function::close_stream()).
///         - The stream submits through stream::base::submit(), the same checks and enqueue as the
///           direct transfers, without the busy flag: the stream claims with its own in-flight
///           count. The direct transfers are rejected on the endpoint.
///         - ep_transfer_complete() hands its transfers to stream::base::complete() instead of the
///           function's callback, and doesn't touch its busy flag. So does ep_transfer_dropped()
///           with a transfer of the active configuration, as cancelled. ep_cancel() and
///           ep_change_stall() work as for any endpoint, their cancellations reach the stream.
class mac : public message_target
{
  public:
    using lpm_support_flags =
        usb::standard::descriptor::device_capability::usb_2p0_extension::attributes;

    [[nodiscard]] virtual usb::speed speed() const { return speed::FULL; }

    /// @brief  The active configuration, safe to read from any context.
    ///         Returned by value: keep a local copy to iterate through it.
    [[nodiscard]] config::view active_config() const
    {
        return active_config_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool configured() const { return active_config().valid(); }

    void set_config(config::view config);

    /// @brief  Sets the buffer used for control transfers to the passed span.
    ///         It must fit the largest reply that is assembled in it (e.g. configuration,
    ///         BOS or string descriptors), and the largest control write (OUT request data)
    ///         that any function or extension accepts: wLength rounded up to whole packets
    ///         of the control endpoint (bMaxPacketSize0).
    ///         The data stage of a control write is always received into this buffer,
    ///         as many controllers write whole packets with DMA, and need a buffer of exactly
    ///         that rounded up size. Receiving into a function's own buffer would need it to
    ///         be sized the same way, and splitting the data stage into several receptions
    ///         isn't supported by every controller driver. So a control write that doesn't fit
    ///         this buffer is stalled, without dispatching the request.
    /// @note   The buffer must be aligned with @ref C2USB_USB_TRANSFER_ALIGN()
    /// @param  buffer: the buffer span available for control transfers
    constexpr void set_control_buffer(const std::span<uint8_t>& buffer)
    {
        ctrl_msg_.buffer_.assign(buffer.data(), buffer.size());
    }

    [[nodiscard]] virtual uint16_t control_ep_max_packet_size(usb::speed speed) const
    {
        return endpoint::packet_size_limit(endpoint::type::CONTROL, speed);
    }

    /// @brief  Opens a data endpoint, in the USB dispatch context.
    /// @param  desc: the endpoint's descriptor in the alternate setting that it's opened in
    ///         An isochronous endpoint must be streamed, an interrupt endpoint must not be.
    /// @return The endpoint's handle, invalid if the port couldn't enable it.
    [[nodiscard]] ep_handle ep_open(const standard::descriptor::endpoint& desc);

    /// @brief  Starts sending a transfer on an IN endpoint, from any thread.
    /// @return ok if the transfer is started, device_or_resource_busy if the endpoint has one
    ///         in flight, connection_reset if the endpoint is closed or the handle stale,
    ///         or the port's error. The endpoint must not be streamed: its stream is its only user.
    result ep_send(const transfer& xfer) { return ep_transfer(xfer, direction::IN); }

    /// @brief  Starts receiving a transfer on an OUT endpoint, from any thread.
    /// @return As @ref ep_send().
    result ep_receive(const transfer& xfer) { return ep_transfer(xfer, direction::OUT); }

    /// @brief  Cancels the endpoint's transfer, from any thread.
    /// @return connection_reset if the handle is stale, otherwise the port's result.
    result ep_cancel(ep_handle eph);

    /// @brief  Closes a data endpoint, in the USB dispatch context. Its transfer's cancellation is
    ///         reported while the handle is still valid, then the handle is cleared. Closing it
    ///         again (e.g. from the cancellation callback) does nothing. A streamed endpoint's
    ///         cancellations are reported to its stream.
    result ep_close(ep_handle& eph);

    [[nodiscard]] virtual bool ep_is_stalled([[maybe_unused]] ep_handle eph) const { return false; }
    /// @brief  Sets or clears the endpoint's halt, from any thread. Not for isochronous endpoints.
    /// @return connection_reset if the handle is stale, otherwise the port's result.
    result ep_change_stall(ep_handle eph, bool stall);

    void init(device& dev_if, const usb::speeds& speeds);
    void deinit(device& dev_if);
    void start();
    void stop();
    [[nodiscard]] bool active() const { return active_.load(); }

    [[nodiscard]] standard::device::status std_status() const
    {
        return to_std_status(std_status_.load());
    }

    // used as bmAttributes in USB 2p0 extension descriptor (LPM)
    [[nodiscard]] virtual lpm_support_flags lpm_support() { return {}; }

    [[nodiscard]] power::state power_state() const { return power_state_.load(); }
    [[nodiscard]] uint32_t granted_bus_current_uA() const;
    result remote_wakeup();

    void set_remote_wakeup(bool enabled) { set_std_status_bit(REMOTE_WAKEUP, enabled); }
    void set_power_source(usb::power::source src)
    {
        set_std_status_bit(SELF_POWERED, src == usb::power::source::DEVICE);
    }

    [[nodiscard]] virtual const config::endpoint&
    ep_address_to_config(endpoint::address addr) const;

    /// @brief  Endpoint handles encode the endpoint address and the configuration generation:
    ///         - bits 0..3 and 7: the endpoint address (its number is never 0, the control
    ///           endpoint has no handle), so masking the handle gives the address
    ///         - bits 4..6: the generation, which changes on every configuration change
    ///         A handle of a previous configuration is therefore rejected by the endpoint
    ///         calls, and its transfers' completions are dropped. The generation doesn't change
    ///         on SET_INTERFACE: an endpoint address belongs to the same function across the
    ///         alternate settings of a configuration.
    [[nodiscard]] ep_handle ep_address_to_handle(endpoint::address addr) const;

    [[nodiscard]] ep_handle ep_config_to_handle(const config::endpoint& ep) const
    {
        return ep_address_to_handle(ep.address());
    }
    [[nodiscard]] static endpoint::address ep_handle_to_address(ep_handle eph)
    {
        return endpoint::address(
            static_cast<uint8_t>(static_cast<unsigned>(eph) & EP_HANDLE_ADDRESS_MASK));
    }
    /// @brief  Tells whether the handle belongs to the current configuration.
    [[nodiscard]] bool ep_handle_current(ep_handle eph) const
    {
        return (static_cast<unsigned>(eph) & EP_HANDLE_GENERATION_MASK) == ep_generation_.load();
    }

    /// @brief  Check whether a high-speed test mode is supported. Only called while the bus
    ///         runs at high-speed, as the test modes are defined for it only.
    /// @param  mode_selector: high byte of request wIndex
    /// @return True if mode_selector is supported
    [[nodiscard]] virtual bool setup_test_mode([[maybe_unused]] uint8_t mode_selector)
    {
        return false;
    }

    /// @brief  Tells whether the endpoint is open, see @ref ep_open() and @ref ep_close().
    [[nodiscard]] bool ep_is_open(endpoint::address addr) const { return open_flags_.test(addr); }

  protected:
    [[nodiscard]] control::request& request() { return ctrl_msg_.request_; }
    [[nodiscard]] const control::request& request() const { return ctrl_msg_.request_; }

    /// @brief  Subclass must allocate endpoint resources for the given configuration.
    /// @param  config: the active endpoints for which endpoints must be allocated
    ///         if empty, only the control endpoints must be allocated
    /// @param  notify_sof: if true, the subclass must enable SOF notifications and call
    ///         sof_trigger() on each SOF event
    virtual void allocate_endpoints([[maybe_unused]] config::active_endpoint_view config = {},
                                    [[maybe_unused]] bool notify_sof = false)
    {}

    /// @brief  Tells whether a completion on the control endpoint in @p ep_dir is
    ///         the data stage (true) or the status stage (false) of the ongoing transfer.
    ///         For ports whose controller reports both alike, e.g. a zero-length data stage.
    [[nodiscard]] bool is_control_data_stage(direction ep_dir) const
    {
        return (request().wLength > 0) and (ep_dir == request().direction());
    }

    /// @brief  The port calls this when a SETUP packet was copied into request().
    ///         An ongoing transfer is aborted first.
    /// @return What the port must do next, depending on the request (not on the size):
    ///         - stalled: STALL the control endpoint
    ///         - control write (OUT, wLength > 0): receive the data stage into the returned
    ///           span of the control buffer. Its size is wLength rounded up to whole packets,
    ///           as DMA controllers write whole packets. The request is dispatched once the
    ///           data is received, see @ref control_ep_data().
    ///         - control read (IN, wLength > 0): send the returned data, which may be empty:
    ///           a zero-length data stage, which is still followed by a status OUT stage
    ///         - no data stage: start the status IN stage
    [[nodiscard]] transfer control_ep_setup();

    /// @brief  The port calls this when a data stage finished.
    ///         For a control write, @p t is the received data in the control buffer, and the
    ///         request is dispatched with it.
    /// @return true to proceed with the status stage, false to STALL the control endpoint
    ///         (rejected, or not a data stage of the ongoing transfer)
    [[nodiscard]] bool control_ep_data(direction ep_dir, const transfer& t);

    /// @brief  The port calls this when the status stage finished. A port whose controller
    ///         doesn't report the status OUT stage of a control read calls it when the
    ///         data IN stage finished instead. The registered target is told once,
    ///         so a later real report is harmless.
    void control_ep_status() { control_ep_end(true); }

    /// @brief  The port calls this in the USB dispatch context when a data endpoint's transfer
    ///         completed or was cancelled. A transfer that was submitted with the handle of a
    ///         previous configuration is dropped (see @ref ep_transfer_dropped()). Otherwise a
    ///         streamed endpoint's transfer goes to its stream; a direct transfer releases the
    ///         endpoint's claim, then goes to the function's callback.
    void ep_transfer_complete(endpoint::address addr, const transfer& t);

    /// @brief  The port calls this instead of @ref ep_transfer_complete() for a transfer whose
    ///         completion isn't delivered (e.g. reported after its endpoint was closed). It
    ///         releases the endpoint's claim, or reports the transfer to its stream as cancelled.
    /// @param  t: the transfer, with its data pointer and the handle it was submitted with
    void ep_transfer_dropped(endpoint::address addr, const transfer& t);

    /// @brief  Tells whether the endpoint is claimed: a transfer is in flight, or a sender is
    ///         about to enqueue one (and may still fail to). For a streamed endpoint the stream
    ///         tells it (@ref stream::base::in_flight()), as it doesn't use the busy flag.
    [[nodiscard]] bool ep_is_claimed(endpoint::address addr) const;

    /// @brief  The state that @ref begin_atomic() saves for @ref end_atomic().
    using atomic_state = uint32_t;

    /// @brief  Starts a section in which the endpoint calls can't interleave with the USB dispatch
    ///         context. A section may start inside another one, so @ref end_atomic() must restore
    ///         the state that its @ref begin_atomic() saved.
    [[nodiscard]] virtual atomic_state begin_atomic() const { return {}; }
    /// @brief  Ends the section started by @ref begin_atomic().
    virtual void end_atomic([[maybe_unused]] atomic_state state) const {}

    /// @brief  Enables the data endpoint in the controller.
    /// @param  desc: the endpoint's descriptor in the alternate setting that it's opened in
    ///         (for a streamed endpoint, with the packet size its stream tells for the setting)
    /// @return true if the endpoint is enabled
    [[nodiscard]] virtual bool ep_enable(const standard::descriptor::endpoint& desc) = 0;

    /// @brief  Disables the data endpoint in the controller. Its transfer's cancellation
    ///         must be reported before returning.
    virtual result ep_disable(endpoint::address addr) = 0;

    /// @brief  Hands the transfer to the controller, in the atomic section. The endpoint is
    ///         claimed and was found open, but the port must still fail if it's disabled since.
    virtual result ep_enqueue(const transfer& xfer) = 0;

    /// @brief  Aborts the endpoint's transfer, in the atomic section.
    virtual result ep_dequeue(endpoint::address addr) = 0;

    /// @brief  Sets or clears the endpoint's halt, in the atomic section.
    virtual result ep_halt(endpoint::address addr, bool stall) = 0;

    virtual void init([[maybe_unused]] const usb::speeds& speeds) {}
    virtual void deinit() {}

    virtual bool set_attached(bool attached) { return attached; }
    /// @brief  The subclass calls this in the USB dispatch context when stop() detaches the
    ///         controller: the host forgets the device, so it's deconfigured.
    void detached();

    virtual result signal_remote_wakeup() { return result::operation_not_supported; }

    [[nodiscard]] bool is_set_address_message() const;
    [[nodiscard]] bool is_test_mode_message() const;

    /// @brief  Restores a handle that a port stored as its raw value, e.g. along with a transfer.
    [[nodiscard]] static ep_handle create_ep_handle(uint8_t raw) { return ep_handle(raw); }

    void bus_reset();

    /// @brief  Calls the functions that requested it, in the USB dispatch context. A port may
    ///         merge several SOFs into one call.
    /// @param  ticks: the port's count of all SOFs, taken in its ISR
    void sof_trigger(uint32_t ticks = 0) const;

    void set_power_state(power::state new_state);

    [[nodiscard]] bool initialized() const { return dev_if_ != nullptr; }

    [[nodiscard]] bool control_in_zlp(const transfer& t) const
    {
        return (not t.empty()) and (request().wLength > t.size()) and
               // the speed is known during control transfers
               // NOLINTNEXTLINE(clang-analyzer-core.DivideZero)
               ((t.size() % control_ep_max_packet_size(speed())) == 0);
    }

    [[nodiscard]] auto control_buffer()
    {
        return std::span<uint8_t>(ctrl_msg_.buffer().begin(), ctrl_msg_.buffer().end());
    }

    /// @brief  The size of the buffer passed to @ref set_control_buffer().
    [[nodiscard]] auto control_buffer_capacity() const { return ctrl_msg_.buffer_.max_size(); }

    constexpr explicit mac(power::state power_state = power::state::L3_OFF)
        : power_state_{power_state}
    {}

  private:
    // the bits of the endpoint address: direction (bit 7) and number (bits 0..3)
    static constexpr uint8_t EP_HANDLE_ADDRESS_MASK = 0x8F;
    // the bits the address leaves unused: bits 4..6
    static constexpr uint8_t EP_HANDLE_GENERATION_MASK = 0x70;
    static constexpr uint8_t EP_HANDLE_GENERATION_STEP = 0x10;

    using status_t = standard::device::status;
    static status_t to_std_status(uint16_t raw)
    {
        status_t status;
        static_cast<le_uint16_t&>(status) = raw;
        return status;
    }
    // the standard status bits that are changed at runtime
    static constexpr uint16_t SELF_POWERED = 1U << decltype(status_t::self_powered)::offset();
    static constexpr uint16_t REMOTE_WAKEUP = 1U << decltype(status_t::remote_wakeup)::offset();

    /// @brief  Sets or clears a bit of the standard status atomically, as the application
    ///         and the USB dispatch context both modify it.
    void set_std_status_bit(uint16_t bit, bool value)
    {
        if (value)
        {
            std_status_.fetch_or(bit);
        }
        else
        {
            std_status_.fetch_and(static_cast<uint16_t>(~bit));
        }
    }

    class message_control : public message
    {
      public:
        friend class mac;
        using message::message;
    };
    /// @brief  Ends the ongoing control transfer, if any, telling its target the result.
    void control_ep_end(bool success);
    /// @brief  Dispatches the request to its handler, and returns the reply.
    const transfer& control_ep_dispatch(buffer::size_type received = 0);

    message_control ctrl_msg_{};
    std::atomic<uint16_t> std_status_;
    std::atomic<power::state> power_state_;
    std::atomic<bool> active_;
    std::atomic<uint8_t> ep_generation_;
#ifndef NDEBUG
    // start() or stop() is running, only to detect overlapping calls
    std::atomic<bool> transitioning_;
#endif
    std::atomic<config::view> active_config_;
    device* dev_if_{};
    // claimed by a sender, or a transfer is in flight: one direct transfer per endpoint
    ep_flags busy_flags_;
    // set when the endpoint is opened, cleared first when it's closed, checked after the claim
    ep_flags open_flags_;

    /// @brief  Runs @p f in the port's atomic section, and returns its result.
    template <typename F>
    [[nodiscard]] result in_atomic_section(const F& f) const
    {
        const auto state = begin_atomic();
        const result res = f();
        end_atomic(state);
        return res;
    }

    /// @brief  Claims the endpoint for a direct transfer and submits it.
    result ep_transfer(const transfer& xfer, direction dir);

    // the streams submit through stream::base::submit(), which calls ep_submit()
    friend class stream::base;
    /// @brief  Checks that the endpoint is open and the handle current, asserts that the endpoint
    ///         is streamed or not as @p streamed tells (by its element in the active
    ///         configuration), and enqueues the transfer with the port, in the atomic section.
    ///         The caller has claimed the endpoint already (with the busy flag for a direct
    ///         transfer, with its own in-flight count for a stream), and releases its claim if this
    ///         fails.
    /// @return connection_reset if the endpoint is closed or closing (e.g. called from its
    ///         cancellation callback), or the handle belongs to a previous configuration;
    ///         otherwise the port's result.
    result ep_submit(const transfer& xfer, bool streamed);
    /// @brief  The same as @ref ep_submit(), without the atomic section: only for the USB dispatch
    ///         context, which the section keeps out, or inside a section.
    /// @note   Defined here to be inlined, as the next transfer of a stream is submitted with it:
    ///         an OUT endpoint refuses the host's packets until then.
    result ep_submit_dispatched(const transfer& xfer, [[maybe_unused]] bool streamed)
    {
        const auto addr = ep_handle_to_address(xfer.endpoint());
        if (not open_flags_.test(addr) or not ep_handle_current(xfer.endpoint())) [[unlikely]]
        {
            // the endpoint is closed or closing (e.g. called from its cancellation callback),
            // or the handle belongs to a previous configuration
            return result::connection_reset;
        }
        assert((ep_address_to_config(addr).is_stream() == streamed) and
               "a streamed endpoint's stream is its only user, a plain one can't have any");
        return ep_enqueue(xfer);
    }
};

} // namespace usb::df
