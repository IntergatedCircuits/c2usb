// SPDX-License-Identifier: MPL-2.0
#include "usb/df/function.hpp"
#include <cassert>
#include <cstdint>
#include <span>
#include <utility>
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/message.hpp"
#include "usb/df/stream/base.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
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

void function::control_request(message& msg, [[maybe_unused]] const config::interface& iface)
{
    return msg.reject();
}

void function::send_string([[maybe_unused]] uint8_t rel_index, string_message& smsg)
{
    return smsg.reject();
}

void function::handle_control_request(message& msg, const config::interface& iface)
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
        return control_request(msg, iface);
    }
}

void function::handle_control_request(message& msg, ep_handle eph)
{
    handle_std_ep_request(msg, eph);
}

function::halt_change function::handle_std_ep_request(message& msg, ep_handle eph)
{
    using namespace standard::endpoint;

    switch (msg.request())
    {
    case SET_FEATURE:
    case CLEAR_FEATURE:
    {
        const bool halt = msg.request() == SET_FEATURE;
        const auto& ep = mac_.load()->ep_address_to_config(mac::ep_handle_to_address(eph));
        // isochronous endpoints have no handshake, so no halt either
        if ((msg.request().wValue == feature::HALT) and
            (ep.type() != endpoint::type::ISOCHRONOUS) and (stall_ep(eph, halt) == result::ok))
        {
            msg.confirm();
            return halt ? halt_change::SET : halt_change::CLEARED;
        }
        break;
    }

    case GET_STATUS:
    {
        status ep_status{};
        ep_status.halt = mac_.load()->ep_is_stalled(eph);
        msg.send_value(ep_status);
        return halt_change::NONE;
    }

    default:
        break;
    }
    msg.reject();
    return halt_change::NONE;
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
    assert(not ep.is_stream());
    if (auto* mac_ptr = mac_.load(); (mac_ptr != nullptr) and not ep.unused())
    {
        return mac_ptr->ep_open(ep.descriptor());
    }
    return {};
}

ep_handle function::open_stream(const config::endpoint& ep, uint8_t alt_setting)
{
    assert(&ep.interface().function() == this);
    auto* const stream = ep.stream();
    assert(stream != nullptr);
    if (auto* mac_ptr = mac_.load(); mac_ptr != nullptr)
    {
        const auto eph = mac_ptr->ep_open(ep.descriptor(alt_setting));
        if (eph.valid())
        {
            stream->attach(*mac_ptr, eph, ep, alt_setting);
        }
        return eph;
    }
    return {};
}

void function::close_ep(ep_handle& eph)
{
    if (auto* mac_ptr = mac_.load(); (mac_ptr != nullptr) and eph.valid())
    {
        assert(not mac_ptr->ep_address_to_config(mac::ep_handle_to_address(eph)).is_stream());
        mac_ptr->ep_close(eph);
    }
}

void function::close_stream(ep_handle& eph)
{
    if (auto* mac_ptr = mac_.load(); (mac_ptr != nullptr) and eph.valid())
    {
        auto closing = std::exchange(eph, {});
        // the endpoints are closed before the configuration changes, so this is its element
        auto* const stream =
            mac_ptr->ep_address_to_config(mac::ep_handle_to_address(closing)).stream();
        assert(stream != nullptr);
        [[assume(stream != nullptr)]];
        mac_ptr->ep_close(closing);
        // detached once disabled, the stream gets no more completions from this opening
        stream->detach();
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

void function::forward_sof(const config::interface& iface, uint32_t ticks) const
{
    const auto* const mac_ptr = mac_.load();
    if (mac_ptr == nullptr)
    {
        return;
    }
    for (const auto& ep : iface.endpoints())
    {
        if (auto* const stream = ep.stream();
            (stream != nullptr) and mac_ptr->ep_is_open(ep.address()))
        {
            stream->sof_callback(ticks);
        }
    }
}

uint8_t function::describe_endpoints(const config::interface& iface, df::buffer& buffer,
                                     uint8_t alt_setting)
{
    uint8_t count = 0;
    for (const auto& ep : iface.endpoints())
    {
        buffer.append(ep.descriptor(alt_setting));
        count++;
    }
    return count;
}

void named_function::send_string([[maybe_unused]] uint8_t rel_index, string_message& smsg)
{
    return smsg.send_string(name_);
}

} // namespace usb::df
