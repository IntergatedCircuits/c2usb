// SPDX-License-Identifier: MPL-2.0
#include "usb/df/class/cdc_acm.hpp"
#include <cassert>
#include <cstdint>
#include <span>
#include "c2usb.hpp"
#include "usb/base.hpp"
#include "usb/class/cdc.hpp"
#include "usb/df/class/cdc.hpp"
#include "usb/df/config.hpp"
#include "usb/df/message.hpp"

namespace usb::df::cdc::acm
{
void function::describe_config(const config::interface& iface, uint8_t if_index,
                               df::buffer& buffer) const
{
    if (iface.primary())
    {
        // although permitted by the standard, some OS-es (notable example is Linux)
        // don't enumerate this function without a notify endpoint present
        assert(iface.endpoints().size() == 1);

        struct acm_desc_set
        {
            usb::cdc::descriptor::call_management call_mgmt{};
            usb::cdc::descriptor::abstract_control_management acm{};
        };
        auto* iface_desc = get_base_functional_descriptors(acm::class_info(), if_index, buffer);
        auto* acm_descs = buffer.allocate<acm_desc_set>();

        acm_descs->call_mgmt.bDataInterface = if_index + 1;
        acm_descs->acm.bmCapabilities.line_control = true;
        acm_descs->acm.bmCapabilities.network_connection = not iface.endpoints()[0].unused();
        // TODO: add logic for the rest of the capabilities
        // acm_descs->acm.bmCapabilities.send_break = false;

        iface_desc->bNumEndpoints = describe_endpoints(iface, buffer);
        assert((iface_desc->bNumEndpoints == 1) and
               (iface.endpoints()[0].address().direction() == direction::IN));
    }
    else
    {
        auto* iface_desc = buffer.allocate<standard::descriptor::interface>();

        iface_desc << acm::data_class_info();
        iface_desc->bInterfaceNumber = if_index;
        iface_desc->bNumEndpoints = describe_endpoints(iface, buffer);
        assert((iface_desc->bNumEndpoints == 2) and
               (iface.endpoints()[0].address().direction() == direction::OUT) and
               (iface.endpoints()[1].address().direction() == direction::IN));
    }
}

void function::control_setup_request(message& msg, const config::interface& iface)
{
    if (!iface.primary())
    {
        return msg.reject();
    }

    using namespace usb::cdc::control;
    switch (msg.request())
    {
    case SET_LINE_CODING:
        return msg.receive_to_buffer();

    case GET_LINE_CODING:
        return msg.send(line_coding());

    case SET_CONTROL_LINE_STATE:
        if (line_config_.bControlLineState != msg.request().wValue.low_byte())
        {
            const auto old_cfg = line_config_;
            line_config_.bControlLineState = msg.request().wValue.low_byte();
            set_line(old_cfg, line_config_);
        }
        return msg.confirm();

    case SEND_BREAK:
        // if 0xFFFF, then break is held until 0x0000 is received
        // uint16_t break_ms = msg.request().wValue;
        // not supported yet (see capabilities)
    default:
        return msg.reject();
    }
}

void function::control_data_complete(message& msg, [[maybe_unused]] const config::interface& iface)
{
    using namespace usb::cdc::control;
    switch (msg.request())
    {
    case SET_LINE_CODING:
        if (msg.data().size() == sizeof(line_coding()))
        {
            auto* recv = std_layout_cast<usb::cdc::serial::line_coding*>(msg.data().data());
            line_config old_cfg = line_config_;
            static_cast<usb::cdc::serial::line_coding&>(line_config_) = *recv;
            set_line(old_cfg, line_config_);
            break;
        }
        return msg.reject();
    default:
        break;
    }

    return msg.confirm();
}

void function::enable(const config::interface& iface, [[maybe_unused]] uint8_t alt_sel)
{
    if (iface.primary())
    {
        open_notify_ep(iface);
    }
    else
    {
        open_data_eps(iface);
    }
}

void function::disable(const config::interface& iface)
{
    if (iface.primary())
    {
        reset_line();
        line_config_ = {};
    }
    cdc::function::disable(iface);
}

void function::ep_callback(const transfer& xfer)
{
    if (xfer.endpoint() == ep_out_handle())
    {
        return data_received(std::span<uint8_t>(xfer.data(), xfer.transferred_size()));
    }
    if (xfer.endpoint() == ep_in_handle())
    {
        return data_sent(std::span<const uint8_t>(xfer.data(), xfer.transferred_size()),
                         xfer.needs_zlp(in_ep_mps()));
    }
    // notification sent
}

} // namespace usb::df::cdc::acm
