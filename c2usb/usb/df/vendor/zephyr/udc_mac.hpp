// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "etl/delegate.h"
#include "usb/df/ep_flags.hpp"
#include "usb/df/mac.hpp"

struct device;
struct net_buf;
struct udc_buf_info;
struct udc_event;

namespace usb::df::zephyr
{
/// @brief  The udc_mac implements the MAC interface to the Zephyr next USB device stack.
class udc_mac : public df::mac
{
  public:
    static constexpr usb::speeds supported_speeds()
    {
        return usb::speeds(usb::speed::FULL
#if CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED
                           ,
                           usb::speed::HIGH
#endif
        );
    }

    udc_mac(const ::device* dev, size_t ctrl_ep_buf_size);
    udc_mac(const ::device* dev, size_t ctrl_ep_buf_size, usb::power::state power_state);
    ~udc_mac() override;

    /// @brief Queues a task to be executed in the USB thread context.
    /// @param task the callable to execute
    /// @return OK if the task was queued, -ENOMSG if the queue is full
    static usb::result queue_task(etl::delegate<void()> task);

    const ::device* driver_device() const { return dev_; }

    static void worker(void*, void*, void*);

  private:
    const ::device* dev_;
    usb::df::ep_flags stall_flags_{};
    usb::df::ep_flags busy_flags_{};
    std::span<::net_buf*> ep_bufs_{};
    ::net_buf* ctrl_buf_{};
    ::net_buf* setup_buf_{};
    ::net_buf* status_buf_{};

    static void event_callback(const ::udc_event& event);
    void set_driver_ctx();
    void ctrl_setup();
    void ctrl_status(usb::direction dir);
    void ctrl_stall(::net_buf* buf, usb::direction dir);
    bool set_attached(bool attached) override;
    void disable();
    void allocate_endpoints(config::active_endpoint_view config = {},
                            bool notify_sof = false) override;
    usb::df::ep_handle ep_address_to_handle(endpoint::address addr) const override;
    endpoint::address ep_handle_to_address(usb::df::ep_handle eph) const;
    usb::df::ep_handle ep_config_to_handle(const usb::df::config::endpoint& ep) const override;
    ::net_buf* const& ep_handle_to_buf(usb::df::ep_handle eph) const;

    void init(const usb::speeds& speeds) override;
    void deinit() override;
    usb::result signal_remote_wakeup() override;
    usb::speed speed() const override;
    uint16_t control_ep_max_packet_size(usb::speed speed) const override;

    bool is_in_control_buffer(const uint8_t* data, size_t size);
    static ::net_buf* move_data_out(::net_buf* buf, usb::df::transfer t);
    void process_ctrl_ep_event(::net_buf* buf, const ::udc_buf_info& info);
    void process_ctrl_ep(::net_buf* buf, const ::udc_buf_info& info);

    static usb::result post_event(const ::udc_event& event);
    void process_event(const ::udc_event& event);
    void process_ep_event(::net_buf* buf);

    usb::result ep_set_stall(endpoint::address addr);
    usb::result ep_clear_stall(endpoint::address addr);
    usb::result ep_transfer(const usb::df::transfer& xfer, usb::direction dir);

    usb::df::ep_handle ep_open(const usb::df::config::endpoint& ep) override;
    usb::result ep_send(const usb::df::transfer& xfer) override;
    usb::result ep_receive(const usb::df::transfer& xfer) override;
    usb::result ep_close(usb::df::ep_handle& eph) override;
    usb::result ep_cancel(usb::df::ep_handle eph) override;
    bool ep_is_stalled(usb::df::ep_handle eph) const override;
    usb::result ep_change_stall(usb::df::ep_handle eph, bool stall) override;

    bool setup_test_mode(uint8_t mode_selector) override;
};

} // namespace usb::df::zephyr
