// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include "usb/df/config.hpp"
#include "usb/df/message.hpp"
#include "usb/df/transfer.hpp"
#include "usb/standard/requests.hpp"

namespace usb::df
{
class mac;

/// @brief  The function is the base class for all USB device functions.
///         It provides the abstract interface for the device class,
///         and it also provides a restricted interface to the mac for its subclasses.
class function : public message_target
{
  public:
    void handle_control_request(message& msg, const config::interface& iface);
    void handle_control_request(message& msg, ep_handle eph);

    virtual void describe_config(const config::interface& iface, uint8_t if_index,
                                 df::buffer& buffer) const = 0;

    void free_string_index() { istr_base_ = 0; }
    void allocate_string_index(istring* pindex)
    {
        // protect agains repeated calls, as the function may be used in multiple interfaces
        if ((istr_base_ == 0) and (istr_count_ > 0))
        {
            istr_base_ = *pindex;
            *pindex += istr_count_;
        }
    }
    bool send_owned_string(istring index, string_message& smsg);

    void init(const config::interface& iface, mac* m);
    void deinit(const config::interface& iface);
    virtual void power_state_change([[maybe_unused]] usb::power::state new_state,
                                    [[maybe_unused]] bool remote_wake)
    {}

    virtual void ep_callback([[maybe_unused]] const transfer& xfer) {}
    virtual void sof_callback([[maybe_unused]] const config::interface& iface) {}

    /// @brief  Get the MS OS 2.0 subset descriptor for this function.
    /// @param  iface: the function's primary interface as stored in the config.
    /// @param  iface_index: the index of the interface
    /// @param  buffer: the control buffer to append the descriptor to
    virtual void get_msos2_subset([[maybe_unused]] const config::interface& iface,
                                  [[maybe_unused]] uint8_t iface_index,
                                  [[maybe_unused]] df::buffer& buffer) const
    {}

  protected:
    ep_handle open_ep(const config::endpoint& ep);
    template <size_t T>
    void open_eps(const config::interface_endpoint_view& eps, std::array<ep_handle, T>& handles)
    {
        assert(eps.size() <= handles.size());
        auto eph = handles.begin();
        for (const auto& ep : eps)
        {
            *eph = open_ep(ep);
            eph++;
        }
    }
    void close_ep(ep_handle& eph);
    template <size_t T>
    void close_eps(std::array<ep_handle, T>& handles)
    {
        for (auto& eph : handles)
        {
            close_ep(eph);
        }
    }
    result send_ep(ep_handle eph, const std::span<const uint8_t>& data);
    result receive_ep(ep_handle eph, const std::span<uint8_t>& data);
    /// @brief  Changes the endpoint's HALT state. Stalling cancels the pending transfer, which
    ///         is reported to @ref ep_callback() as for @ref cancel_ep(), in the same context.
    result stall_ep(ep_handle eph, bool stall);
    /// @brief  Cancels the pending transfer of the endpoint, which is reported to
    ///         @ref ep_callback() as cancelled. A new transfer may be started in that callback.
    /// @note   In the USB device's own context (e.g. in a callback) the cancellation is reported
    ///         before this returns, so the transfer's buffer can be released afterwards.
    ///         From other contexts it depends on the MAC: some report it before returning,
    ///         in the calling context (e.g. MCUX), others only request it, and report it later,
    ///         in the device's context, or the completion if the transfer finished first
    ///         (e.g. Zephyr UDC). The buffer must be kept until the callback.
    result cancel_ep(ep_handle eph);

    /// @brief  Called once per control transfer addressed to one of the function's interfaces,
    ///         when the request is complete from the host's side:
    ///         - IN and no-data requests: after the SETUP stage
    ///         - OUT requests with data: after the whole data stage was received into the
    ///           control buffer, see @ref message::data()
    ///         The request must be replied to before returning: send data for IN requests,
    ///         confirm() or reject() otherwise. Without a reply, the request is rejected.
    ///         A control write that doesn't fit the control buffer is stalled without
    ///         calling this, see @ref mac::set_control_buffer().
    ///         To be told how the transfer ends, call @ref message::notify_completion().
    /// @param  msg: the control message to reply to
    /// @param  iface: the interface the request is addressed to
    virtual void control_request(message& msg, const config::interface& iface);
    /// @brief  Called when the host requests an endpoint HALT state change.
    ///         The MAC must reset the endpoint's data toggle when the halt is cleared.
    /// @return true to accept the change, false to STALL the request
    virtual bool control_endpoint_state([[maybe_unused]] ep_handle eph,
                                        // NOLINTNEXTLINE(performance-unnecessary-value-param)
                                        [[maybe_unused]] standard::endpoint::status new_state)
    {
        return true;
    }

    virtual void send_string(uint8_t rel_index, string_message& smsg);

    [[nodiscard]] virtual uint8_t
    get_alt_setting([[maybe_unused]] const config::interface& iface) const
    {
        return 0;
    }

    virtual void enable([[maybe_unused]] const config::interface& iface,
                        [[maybe_unused]] uint8_t alt_sel)
    {}
    virtual void disable([[maybe_unused]] const config::interface& iface) {}

    constexpr explicit function(istring istr_count)
        : istr_count_(istr_count)
    {}

    [[nodiscard]] istring to_istring(istring relative_index) const
    {
        return (istr_count_ == 0) ? 0 : istr_base_ + relative_index;
    }

    [[nodiscard]] static uint8_t describe_endpoints(const config::interface& iface,
                                                    df::buffer& buffer);

    [[nodiscard]] bool configured() const { return mac_.load() != nullptr; }

    [[nodiscard]] bool suspended() const;

  private:
    void restart(const config::interface& iface, uint8_t alt_sel)
    {
        disable(iface);
        enable(iface, alt_sel);
    }

    // written by the MAC context, read by the endpoint calls from any context
    std::atomic<mac*> mac_;
    const istring istr_count_{};
    istring istr_base_{};
#if CONFIG_C2USB_FUNCTION_SUSPEND
    usb::standard::interface::status std_status_{};
#endif
};

class named_function : public function
{
  public:
    [[nodiscard]] constexpr bool is_named() const { return name_ != nullptr; }
    [[nodiscard]] constexpr const char_t* name() const { return name_; }

  protected:
    constexpr explicit named_function(const char_t* name = {})
        : function(static_cast<istring>(name != nullptr)), name_(name)
    {}
    constexpr named_function(const char_t* name, istring istr_extra_count)
        : function(istring(name != nullptr) + istr_extra_count), name_(name)
    {}

    void send_string(uint8_t rel_index, string_message& smsg) override;

    [[nodiscard]] istring name_istring() const { return is_named() ? to_istring(0) : 0; }

  private:
    const char_t* const name_{};
};

} // namespace usb::df
