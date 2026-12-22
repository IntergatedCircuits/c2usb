// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "usb/df/class/cdc.hpp"
#include "usb/df/stream/bulk_in.hpp"
#include "usb/df/stream/bulk_out.hpp"

// vendor headers (e.g. STM32 CMSIS) may define this as a peripheral instance macro
#pragma push_macro("USB")
#undef USB

namespace usb::df::cdc::acm
{
constexpr usb::class_info class_info()
{
    return {usb::cdc::CLASS_CODE, usb::cdc::subclass::ABSTRACT_CONTROL_MODEL,
            usb::cdc::protocol_code::ITU_T_Vp250};
}
constexpr usb::class_info data_class_info()
{
    return {usb::cdc::data::CLASS_CODE, usb::cdc::data::SUBCLASS_CODE,
            usb::cdc::data::protocol_code::USB};
}

struct line_config : public usb::cdc::serial::line_coding
{
    uint8_t bControlLineState{};

    [[nodiscard]] bool data_terminal_ready() const { return (bControlLineState & 1) != 0; }
    [[nodiscard]] bool request_to_send() const { return (bControlLineState & 2) != 0; }
};

/// @brief  A CDC-ACM function whose data endpoints are served by bulk streams, which the subclass
///         owns. They run while the data interface is enabled, regardless of the line state (DTR),
///         and they're resumed with the bus, and after an endpoint's halt is cleared. Any other
///         failure is the subclass's to retry, see `stream::bulk::on_retry_needed()`.
class function : public cdc::function
{
  public:
    using line_config = acm::line_config;

    /// @brief  The configuration entry, with the data endpoints bound to the streams.
    [[nodiscard]] df::config::elements<5>
    config_entry(const config::endpoint::descriptor_type& out_ep,
                 const config::endpoint::descriptor_type& in_ep,
                 const config::endpoint& notify_in_ep)
    {
        return cdc::function::config_entry(config::endpoint(out_ep, rx_),
                                           config::endpoint(in_ep, tx_), notify_in_ep, 0);
    }

    /// @brief  As above, with an unused notification endpoint.
    [[nodiscard]] df::config::elements<5> config_entry(usb::speed speed,
                                                       endpoint::address out_ep_addr,
                                                       endpoint::address in_ep_addr,
                                                       endpoint::address notify_in_ep_addr)
    {
        return config_entry(config::endpoint::bulk(out_ep_addr, speed),
                            config::endpoint::bulk(in_ep_addr, speed),
                            unused_notify_ep(speed, notify_in_ep_addr));
    }

    virtual void set_line([[maybe_unused]] const line_config& old_cfg,
                          [[maybe_unused]] const line_config& new_cfg)
    {}
    virtual void reset_line() {}
    [[nodiscard]] auto& get_line_config() const { return line_config_; }

    using cdc::function::notify;

  protected:
    /// @param  rx: the stream of the OUT endpoint
    /// @param  tx: the stream of the IN endpoint
    function(const char_t* name, stream::bulk_out& rx, stream::bulk_in& tx)
        : cdc::function(name), rx_(rx), tx_(tx)
    {}

    /// @return the element of the notification endpoint, which is described, but not used
    [[nodiscard]] static config::endpoint unused_notify_ep(usb::speed speed, endpoint::address addr)
    {
        return {config::endpoint::interrupt(
                    addr, sizeof(usb::cdc::notification::header),
                    endpoint::interval::from_rate(speed, std::chrono::milliseconds(128))),
                true};
    }

    void enable(const config::interface& iface, uint8_t alt_sel) override;
    void disable(const config::interface& iface) override;
    void power_state_change(usb::power::state new_state, bool remote_wake) override;
    void handle_control_request(message& msg, ep_handle eph) override;

    /// @brief  Retries what the streams couldn't transfer (e.g. while suspended or halted).
    void resume()
    {
        rx_.resume();
        tx_.resume();
    }

  private:
    using capabilities = usb::cdc::descriptor::abstract_control_management::capabilities;

    void describe_config(const config::interface& iface, uint8_t if_index,
                         df::buffer& buffer) const override;
    void control_request(message& msg, const config::interface& iface) override;

    [[nodiscard]] auto& line_coding() const
    {
        return static_cast<const usb::cdc::serial::line_coding&>(line_config_);
    }
    [[nodiscard]] auto& line_coding()
    {
        return static_cast<usb::cdc::serial::line_coding&>(line_config_);
    }

    stream::bulk_out& rx_;
    stream::bulk_in& tx_;
    line_config line_config_{};
};

} // namespace usb::df::cdc::acm

#pragma pop_macro("USB")
