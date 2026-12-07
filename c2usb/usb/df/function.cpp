// SPDX-License-Identifier: MPL-2.0
#include "usb/df/function.hpp"
#include <cassert>
#include <cstdint>
#include <span>
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/transfer.hpp"
#include "usb/standard/descriptors.hpp"
#include "usb/standard/requests.hpp"

namespace usb::df
{
bool function::send_owned_string(istring index, string_message& smsg)
{
    if ((istr_base_ <= index) and (index < (istr_base_ + istr_count_)))
    {
        send_string(index - istr_base_, smsg);
        return true;
    }
    return false;
}

void function::control_setup_request(message& msg, [[maybe_unused]] const config::interface& iface)
{
    return msg.reject();
}

void function::control_data_complete(message& msg, [[maybe_unused]] const config::interface& iface)
{
    return msg.confirm();
}

void function::send_string([[maybe_unused]] uint8_t rel_index, string_message& smsg)
{
    return smsg.reject();
}

void function::handle_control_setup(message& msg, const config::interface& iface)
{
    using namespace standard::interface;

    switch (msg.request())
    {
    case GET_INTERFACE:
    {
        return msg.send_value(get_alt_setting(iface));
    }

    case SET_INTERFACE:
        if (uint8_t alt_selector = msg.request().wValue.low_byte();
            alt_selector < iface.alt_setting_count())
        {
            restart(iface, alt_selector);
            return msg.confirm();
        }
        return msg.reject();

#if CONFIG_C2USB_FUNCTION_SUSPEND
    case SET_FEATURE:
    case CLEAR_FEATURE:
    {
        if ((iface.primary()) and (msg.request().wValue == feature::FUNCTION_SUSPEND))
        {
            suspend_options opts{msg.request().wIndex.high_byte()};
            // TODO: track suspend state in member variable
            std_status_.remote_wakeup = opts.remote_wake_enable;
            power_state_change(opts.suspend ? usb::power::state::L2_SUSPEND
                                            : usb::power::state::L0_ON,
                               opts.remote_wake_enable);
            return msg.confirm();
        }
        else
        {
            return msg.reject();
        }
    }

    case GET_STATUS:
    {
        auto status = std_status_;
        if (not iface.primary())
        {
            status = {};
        }
        return msg.send_value(status);
    }
#endif

    default:
        return control_setup_request(msg, iface);
    }
}

void function::handle_control_setup(message& msg, ep_handle eph)
{
    using namespace standard::endpoint;
    status ep_status{};

    switch (msg.request())
    {
    case SET_FEATURE:
    case CLEAR_FEATURE:
        if (msg.request().wValue == feature::HALT)
        {
            ep_status.halt = msg.request() == SET_FEATURE;
            if (control_endpoint_state(eph, ep_status) and
                (stall_ep(eph, ep_status.halt) == result::ok))
            {
                return msg.confirm();
            }
        }
        return msg.reject();

    case GET_STATUS:
        ep_status.halt = mac_.load()->ep_is_stalled(eph);
        return msg.send_value(ep_status);

    default:
        return msg.reject();
    }
}

void function::handle_control_data(message& msg, const config::interface& iface)
{
    return control_data_complete(msg, iface);
}

void function::init(const config::interface& iface, mac* m)
{
    mac_.store(m);
#if CONFIG_C2USB_FUNCTION_SUSPEND
    std_status_.remote_wakeup = false;
#endif
    enable(iface, 0);
}

void function::deinit(const config::interface& iface)
{
    disable(iface);
    if (iface.primary())
    {
        mac_.store(nullptr);
    }
}

ep_handle function::open_ep(const config::endpoint& ep)
{
    assert(&ep.interface().function() == this);
    if (auto* mac_ptr = mac_.load(); (mac_ptr != nullptr) and not ep.unused())
    {
        return mac_ptr->ep_open(ep);
    }
    return {};
}

void function::close_ep(ep_handle& eph)
{
    if (auto* mac_ptr = mac_.load(); (mac_ptr != nullptr) and eph.valid())
    {
        mac_ptr->ep_close(eph);
    }
}

usb::result function::send_ep(ep_handle eph, const std::span<const uint8_t>& data)
{
    if (auto* mac_ptr = mac_.load(); (mac_ptr != nullptr) and eph.valid())
    {
        transfer xfer{eph, data.data(), uint16_t(data.size())};
        return mac_ptr->ep_send(xfer);
    }
    return usb::result::connection_reset;
}

usb::result function::receive_ep(ep_handle eph, const std::span<uint8_t>& data)
{
    if (auto* mac_ptr = mac_.load(); (mac_ptr != nullptr) and eph.valid())
    {
        transfer xfer{eph, data.data(), uint16_t(data.size())};
        return mac_ptr->ep_receive(xfer);
    }
    return usb::result::connection_reset;
}

usb::result function::stall_ep(ep_handle eph, bool stall)
{
    if (auto* mac_ptr = mac_.load(); (mac_ptr != nullptr) and eph.valid())
    {
        return mac_ptr->ep_change_stall(eph, stall);
    }
    return usb::result::connection_reset;
}

usb::result function::cancel_ep(ep_handle eph)
{
    if (auto* mac_ptr = mac_.load(); (mac_ptr != nullptr) and eph.valid())
    {
        return mac_ptr->ep_cancel(eph);
    }
    return usb::result::connection_reset;
}

bool function::suspended() const
{
    if (auto* mac_ptr = mac_.load(); mac_ptr != nullptr)
    {
        return mac_ptr->power_state() == power::state::L2_SUSPEND;
    }
    return true;
}

message* function::pending_message()
{
    if (auto* mac_ptr = mac_.load(); mac_ptr != nullptr)
    {
        return mac_ptr->get_pending_message(this);
    }
    return nullptr;
}

uint8_t function::describe_endpoints(const config::interface& iface, df::buffer& buffer)
{
    uint8_t count = 0;
    for (const auto& ep : iface.endpoints())
    {
        buffer.append(static_cast<const standard::descriptor::endpoint&>(ep));
        count++;
    }
    return count;
}

void named_function::send_string([[maybe_unused]] uint8_t rel_index, string_message& smsg)
{
    return smsg.send_string(name_);
}

} // namespace usb::df
