// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include "usb/df/config.hpp"
#include "usb/df/message.hpp"
#include "usb/speeds.hpp"
#include "usb/standard/descriptors.hpp"
#include "usb/standard/requests.hpp"

namespace usb::df
{
class device;
class transfer;

/// @brief  The mac class serves as the USB device's Media Access Controller,
///         allowing access to bus resources.
///         It is a @ref message_target itself, to apply SET_ADDRESS and TEST_MODE
///         after their status stage.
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
    [[nodiscard]] virtual ep_handle ep_open([[maybe_unused]] const config::endpoint& ep)
    {
        return {};
    }
    virtual result ep_send([[maybe_unused]] const transfer& xfer) = 0;
    virtual result ep_receive([[maybe_unused]] const transfer& xfer) = 0;
    virtual result ep_cancel([[maybe_unused]] ep_handle eph) { return result::not_supported; }
    virtual result ep_close([[maybe_unused]] ep_handle& eph) { return result::not_supported; }

    [[nodiscard]] virtual bool ep_is_stalled([[maybe_unused]] ep_handle eph) const { return false; }
    virtual result ep_change_stall([[maybe_unused]] ep_handle eph, [[maybe_unused]] bool stall)
    {
        return result::not_supported;
    }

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
        return (static_cast<unsigned>(eph) & EP_HANDLE_GENERATION_MASK) ==
               ep_generation_.load();
    }

    /// @brief  Check whether a high-speed test mode is supported. Only called while the bus
    ///         runs at high-speed, as the test modes are defined for it only.
    /// @param  mode_selector: high byte of request wIndex
    /// @return True if mode_selector is supported
    [[nodiscard]] virtual bool setup_test_mode([[maybe_unused]] uint8_t mode_selector)
    {
        return false;
    }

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
    void ep_transfer_complete(endpoint::address addr, const transfer& t) const;
    virtual void init([[maybe_unused]] const usb::speeds& speeds) {}
    virtual void deinit() {}
    virtual bool set_attached(bool attached) { return attached; }
    /// @brief  The subclass calls this in the MAC context after stop() detached the controller:
    ///         the host forgets the device, so it's deconfigured.
    void detached();
    virtual result signal_remote_wakeup() { return result::operation_not_supported; }

    [[nodiscard]] bool is_set_address_message() const;
    [[nodiscard]] bool is_test_mode_message() const;

    /// @brief  Restores a handle that a port stored as its raw value, e.g. along with a transfer.
    [[nodiscard]] static ep_handle create_ep_handle(uint8_t raw) { return ep_handle(raw); }

    void bus_reset();

    void sof_trigger() const;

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
    ///         and the USB thread both modify it.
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
    // the raw standard::device::status, which isn't trivially copyable
    std::atomic<uint16_t> std_status_;
    std::atomic<power::state> power_state_;
    // the application's intent, set before acting on it, so the USB thread follows it
    std::atomic<bool> active_;
    // the generation of the endpoint handles, changed by every set_config(),
    // kept in its handle bit positions (EP_HANDLE_GENERATION_MASK)
    std::atomic<uint8_t> ep_generation_;
#ifndef NDEBUG
    // start() or stop() is running, only to detect overlapping calls
    std::atomic<bool> transitioning_;
#endif
    // written by the MAC context, read by any context
    std::atomic<config::view> active_config_;
    device* dev_if_{};
};

} // namespace usb::df
