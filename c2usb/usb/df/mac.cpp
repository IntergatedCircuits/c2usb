// SPDX-License-Identifier: MPL-2.0
#include "usb/df/mac.hpp"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include "c2usb.hpp"
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/device.hpp"
#include "usb/df/function.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
#include "usb/speeds.hpp"
#include "usb/standard/requests.hpp"

namespace usb::df
{
void mac::init(device& dev_if, const usb::speeds& speeds)
{
    dev_if_ = &dev_if;
    init(speeds);
}

void mac::deinit([[maybe_unused]] device& dev_if)
{
    assert(&dev_if == dev_if_);
    stop();
    deinit();
    dev_if_ = nullptr;
}

void mac::start()
{
#ifndef NDEBUG
    [[maybe_unused]] const bool overlapping = transitioning_.exchange(true);
    assert(not overlapping and "start() and stop() must not be called concurrently");
#endif
    // the intent is published first, so that a VBUS event processed meanwhile attaches
    if (not active_.exchange(true))
    {
        set_attached(true);
    }
#ifndef NDEBUG
    transitioning_.store(false);
#endif
}

void mac::stop()
{
#ifndef NDEBUG
    [[maybe_unused]] const bool overlapping = transitioning_.exchange(true);
    assert(not overlapping and "start() and stop() must not be called concurrently");
#endif
    // the intent is published first, so that a VBUS event processed meanwhile doesn't attach
    if (active_.exchange(false))
    {
        set_attached(false);
        // the host forgets the device on detach, a new connection starts without remote wakeup
        set_remote_wakeup(false);
    }
#ifndef NDEBUG
    transitioning_.store(false);
#endif
}

void mac::detached()
{
    assert(dev_if_ != nullptr);
    dev_if_->on_detach();
}

void mac::bus_reset()
{
    set_remote_wakeup(false);
    bool power_change = power_state() != power::state::L0_ON;
    power_state_.store(power::state::L0_ON);
    assert(dev_if_ != nullptr);
    dev_if_->on_bus_reset(power_change ? device::event::POWER_STATE_CHANGE : device::event::NONE);
    allocate_endpoints();
}

void mac::set_power_state(power::state new_state)
{
    if (new_state == power_state())
    {
        return;
    }
    if (new_state == power::state::L3_OFF)
    {
        // the host forgets the device on power loss, as on detach
        set_remote_wakeup(false);
    }
    power_state_.store(new_state);
    assert(dev_if_ != nullptr);
    dev_if_->on_power_state_change(new_state);
}

uint32_t mac::granted_bus_current_uA() const
{
    switch (power_state())
    {
    case power::state::L3_OFF:
        return 0;
    case power::state::L2_SUSPEND:
        return 2'500;
    default:
        if (configured())
        {
            return active_config().info().max_power_mA() * 1'000;
        }
        return 100'000;
    }
}

void mac::set_config(config::view config)
{
    // invalidate the handles of the previous configuration, before any endpoint is opened
    ep_generation_.store(static_cast<uint8_t>(
        (static_cast<unsigned>(ep_generation_.load()) + EP_HANDLE_GENERATION_STEP) &
        EP_HANDLE_GENERATION_MASK));
    const bool notify_sof = std::ranges::any_of(
        config.interfaces(), [](const config::interface& iface) { return iface.sof_notify(); });
    allocate_endpoints(config.active_endpoints(), notify_sof);
    // publish after the endpoints are allocated
    active_config_.store(config, std::memory_order_release);
}

usb::result mac::remote_wakeup()
{
    if (!std_status().remote_wakeup)
    {
        return usb::result::operation_not_permitted;
    }
    if (power_state() == power::state::L0_ON)
    {
        return usb::result::already_connected;
    }
    if (power_state() == power::state::L3_OFF)
    {
        return usb::result::not_connected;
    }
    return signal_remote_wakeup();
}

transfer mac::control_ep_setup()
{
    ctrl_msg_.set_pending();
    dev_if_->on_control_setup(ctrl_msg_);
    assert(!ctrl_msg_.pending_);
    return ctrl_msg_.data_;
}

bool mac::control_ep_data(direction ep_dir, const transfer& t)
{
    if (ep_dir != request().direction())
    {
        return false;
    }
    if (not t.empty())
    {
        ctrl_msg_.set_pending(t);
        dev_if_->on_control_data(ctrl_msg_);
        assert(!ctrl_msg_.pending_);
        return !ctrl_msg_.data_.stalled();
    }
    return true;
}

void mac::ep_transfer_complete(endpoint::address addr, const transfer& t) const
{
    if (not ep_handle_current(t.endpoint())) [[unlikely]]
    {
        // submitted with the handle of a previous configuration, after the endpoint was closed
        return;
    }
    assert(configured());
    if (const auto& ep = ep_address_to_config(addr); ep.valid())
    {
        ep.interface().function().ep_callback(t);
    }
}

void mac::sof_trigger() const
{
    // it is only correct to deliver SOF notifications if the device is configured and the function
    // has requested them, however this call is no-op if not configured
    // assert(configured());
    const auto config = active_config();
    for (const auto& iface : config.interfaces())
    {
        if (iface.sof_notify())
        {
            iface.function().sof_callback(iface);
        }
    }
}

bool mac::is_set_address_message() const
{
    using namespace usb::standard::device;
    return (request() == SET_ADDRESS);
}

bool mac::is_test_mode_message() const
{
    using namespace usb::standard::device;
    return (request() == SET_FEATURE) and (request().wValue == feature::TEST_MODE);
}

const config::endpoint& mac::ep_address_to_config(endpoint::address addr) const
{
    const auto config = active_config();
    return config.endpoints().at(addr);
}

ep_handle mac::ep_address_to_handle(endpoint::address addr) const
{
    if ((addr.number() == 0) or not configured())
    {
        return {};
    }
    return ep_handle(static_cast<uint8_t>(
        static_cast<unsigned>(ep_generation_.load()) |
        (static_cast<unsigned>(static_cast<uint8_t>(addr)) & EP_HANDLE_ADDRESS_MASK)));
}

} // namespace usb::df
