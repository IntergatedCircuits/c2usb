// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <cstdint>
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
    /// @brief  Called once per control transfer addressed to one of the function's endpoints, of
    ///         any request type, at the same point as @ref control_request(). By default only the
    ///         standard requests are handled. An override handles what it specializes, and passes
    ///         the rest to @ref handle_std_ep_request().
    ///         The request must be replied to exactly once before returning.
    /// @param  msg: the control message to reply to
    /// @param  eph: the handle of the endpoint the request is addressed to, which may be closed
    virtual void handle_control_request(message& msg, ep_handle eph);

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
    /// @brief  Called on SOF in the USB dispatch context, while configured, if the interface has
    ///         sof_notify() set. A port may merge several SOFs into one call.
    /// @param  iface: the interface that requested the notification
    /// @param  ticks: wrapping count of all SOFs, the difference tells the number of merged ones.
    ///         It is never reset, so only differences mean anything.
    virtual void sof_callback([[maybe_unused]] const config::interface& iface,
                              [[maybe_unused]] uint32_t ticks)
    {}

    /// @brief  Get the MS OS 2.0 subset descriptor for this function.
    /// @param  iface: the function's primary interface as stored in the config.
    /// @param  iface_index: the index of the interface
    /// @param  buffer: the control buffer to append the descriptor to
    virtual void get_msos2_subset([[maybe_unused]] const config::interface& iface,
                                  [[maybe_unused]] uint8_t iface_index,
                                  [[maybe_unused]] df::buffer& buffer) const
    {}

  protected:
    /// @brief  Opens a plain endpoint, in the device's context. A streamed one (the stream
    ///         variant of @ref config::endpoint) is opened with @ref open_stream() instead.
    /// @param  ep: the endpoint's element in the active configuration
    /// @return the endpoint's handle, invalid if it couldn't be opened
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
    /// @brief  Opens a streamed endpoint, in the device's context, and attaches its stream, which
    ///         serves it until it's closed with @ref close_stream(): its transfers aren't
    ///         reported to @ref ep_callback(), and @ref send_ep() and @ref receive_ep() are
    ///         refused on it.
    /// @param  ep: the endpoint's stream element in the active configuration
    /// @param  alt_setting: the alternate setting of the endpoint's interface, which the stream
    ///         is told
    /// @return the endpoint's handle, invalid if it couldn't be opened
    ep_handle open_stream(const config::endpoint& ep, uint8_t alt_setting = 0);
    /// @brief  Opens each endpoint of @p eps with @ref open_stream(), all of them streamed.
    template <size_t T>
    void open_streams(const config::interface_endpoint_view& eps, std::array<ep_handle, T>& handles,
                      uint8_t alt_setting = 0)
    {
        assert(eps.size() <= handles.size());
        auto eph = handles.begin();
        for (const auto& ep : eps)
        {
            *eph = open_stream(ep, alt_setting);
            eph++;
        }
    }
    /// @brief  Closes a plain endpoint, see @ref mac::ep_close().
    void close_ep(ep_handle& eph);
    template <size_t T>
    void close_eps(std::array<ep_handle, T>& handles)
    {
        for (auto& eph : handles)
        {
            close_ep(eph);
        }
    }
    /// @brief  Closes a streamed endpoint, then detaches its stream, in the device's context.
    ///         The handle is cleared first, so closing it again from the stream's cancellation
    ///         callback does nothing, instead of detaching the stream too early.
    void close_stream(ep_handle& eph);
    /// @brief  Closes each handle with @ref close_stream(), all of them streamed.
    template <size_t T>
    void close_streams(std::array<ep_handle, T>& handles)
    {
        for (auto& eph : handles)
        {
            close_stream(eph);
        }
    }
    /// @brief  Forwards a @ref sof_callback() to the interface's streams whose endpoint is open.
    void forward_sof(const config::interface& iface, uint32_t ticks) const;
    result send_ep(ep_handle eph, const std::span<const uint8_t>& data);
    result receive_ep(ep_handle eph, const std::span<uint8_t>& data);
    /// @brief  Changes the endpoint's HALT state. Stalling cancels the pending transfer, which
    ///         is reported to @ref ep_callback() as for @ref cancel_ep(), in the same context.
    result stall_ep(ep_handle eph, bool stall);
    /// @brief  Cancels the pending transfer of the endpoint, which is reported to
    ///         @ref ep_callback() as cancelled. A new transfer may be started in that callback.
    /// @note   In the USB dispatch context (e.g. in a callback) the cancellation is reported
    ///         before this returns, so the transfer's buffer can be released afterwards.
    ///         From other contexts it depends on the MAC: some report it before returning,
    ///         in the calling context (e.g. MCUX), others only request it, and report it later,
    ///         in the USB dispatch context, or the completion if the transfer finished first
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
    /// @brief  What the host has done to an endpoint's halt, even if it was in that state already.
    enum class halt_change : uint8_t
    {
        NONE,
        SET,
        CLEARED,
    };
    /// @brief  Handles the standard endpoint requests, and rejects any other, so it always replies.
    ///         The halt requests of isochronous endpoints are rejected.
    ///         The MAC must reset the endpoint's data toggle when the halt is cleared.
    /// @return the HALT change that was applied, e.g. to resume a stream once the halt is cleared
    halt_change handle_std_ep_request(message& msg, ep_handle eph);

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

    /// @brief  Appends the descriptors of the interface's endpoints, as they are in an alternate
    ///         setting. A streamed endpoint's descriptor tells its stream's values for the
    ///         setting (see @ref stream::base), a plain one's is the same in every setting.
    /// @return the number of endpoint descriptors appended
    [[nodiscard]] static uint8_t describe_endpoints(const config::interface& iface,
                                                    df::buffer& buffer, uint8_t alt_setting = 0);

    [[nodiscard]] bool configured() const { return mac_.load() != nullptr; }

    [[nodiscard]] bool suspended() const;

  private:
    void restart(const config::interface& iface, uint8_t alt_sel)
    {
        disable(iface);
        enable(iface, alt_sel);
    }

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
