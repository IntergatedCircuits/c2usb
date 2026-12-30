// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "usb/df/class/cdc.hpp"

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

class function : public cdc::function
{
  public:
    [[nodiscard]] df::config::elements<5> config_entry(const config::endpoint& out_ep,
                                                       const config::endpoint& in_ep,
                                                       const config::endpoint& notify_in_ep)
    {
        return cdc::function::config_entry(out_ep, in_ep, notify_in_ep, 0);
    }

    // unused notification endpoint
    [[nodiscard]] df::config::elements<5> config_entry(usb::speed speed,
                                                       endpoint::address out_ep_addr,
                                                       endpoint::address in_ep_addr,
                                                       endpoint::address notify_in_ep_addr)
    {
        return config_entry(
            config::endpoint::bulk(out_ep_addr, speed, true),
            config::endpoint::bulk(in_ep_addr, speed),
            config::endpoint(
                config::endpoint::interrupt(
                    notify_in_ep_addr, sizeof(usb::cdc::notification::header),
                    endpoint::interval::from_rate(speed, std::chrono::milliseconds(128))),
                true));
    }

    using line_config = acm::line_config;

    constexpr explicit function(const char_t* name = {})
        : cdc::function(name)
    {}

    virtual void set_line([[maybe_unused]] const line_config& old_cfg,
                          [[maybe_unused]] const line_config& new_cfg)
    {}
    virtual void reset_line() {}
    [[nodiscard]] auto& get_line_config() const { return line_config_; }

    using cdc::function::notify;
    using cdc::function::send_data;
    virtual void data_sent([[maybe_unused]] const std::span<const uint8_t>& tx,
                           [[maybe_unused]] bool needs_zlp)
    {
        // if more data was produced, send that
        // else if needs_zlp: send_data({});
    }
    using cdc::function::receive_data;
    virtual void data_received([[maybe_unused]] const std::span<uint8_t>& rx) {}
    /// @brief  Called when the data endpoints are closed. The transfers in flight end there,
    ///         without a data_sent() or data_received() call, so their buffers can be reused.
    virtual void data_closed() {}

  private:
    using capabilities = usb::cdc::descriptor::abstract_control_management::capabilities;

    void describe_config(const config::interface& iface, uint8_t if_index,
                         df::buffer& buffer) const override;
    void control_request(message& msg, const config::interface& iface) override;
    void enable(const config::interface& iface, uint8_t alt_sel) override;
    void disable(const config::interface& iface) override;
    void ep_callback(const transfer& xfer) override;

    [[nodiscard]] auto& line_coding() const
    {
        return static_cast<const usb::cdc::serial::line_coding&>(line_config_);
    }
    [[nodiscard]] auto& line_coding()
    {
        return static_cast<usb::cdc::serial::line_coding&>(line_config_);
    }

    line_config line_config_{};
};

} // namespace usb::df::cdc::acm

#pragma pop_macro("USB")
