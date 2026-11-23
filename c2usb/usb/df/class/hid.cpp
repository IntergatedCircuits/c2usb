// SPDX-License-Identifier: MPL-2.0
#include "usb/df/class/hid.hpp"
#include <cassert>
#include <cstdint>
#include <span>
#include "c2usb.hpp"
#include "hid/application.hpp"
#include "hid/transport.hpp"
#include "usb/base.hpp"
#include "usb/class/hid.hpp"
#include "usb/df/config.hpp"
#include "usb/df/message.hpp"
#include "usb/df/transfer.hpp"
#include "usb/standard/descriptors.hpp"
#include "usb/standard/requests.hpp"
#include <hid/report.hpp>
#include <magic_enum/magic_enum.hpp>

using namespace ::hid;
using namespace usb;

namespace usb::df::hid
{
void app_base_function::start(const config::interface& iface, ::hid::boot::mode prot)
{
    disable(iface);

    // open endpoints
    open_eps(iface.endpoints(), ephs_);
    assert(ep_in_handle().valid());

    // start application
    transport::start(app_, slot_,
                     {.transport = this, .channel = channel::USB, .boot_protocol = prot});
}

void app_base_function::disable([[maybe_unused]] const config::interface& iface)
{
    transport::stop(app_, slot_);
    close_eps(ephs_);
}

void app_base_function::power_state_change(usb::power::state new_state,
                                           [[maybe_unused]] bool remote_wake)
{
    transport::suspend(slot_.get(), new_state != usb::power::state::L0_ON);
}

c2usb::result app_base_function::send_report(::hid::session& sess,
                                             const std::span<const uint8_t>& data)
{
    if (!slot_.accepts(sess))
    {
        return result::connection_reset;
    }
    return send_ep(ep_in_handle(), data);
}

c2usb::result app_base_function::cancel_report_send(::hid::session& sess)
{
    if (!slot_.accepts(sess))
    {
        return result::connection_reset;
    }
    // while the bus is active, the transfer might be partially or fully sent already,
    // only cancel when the host is guaranteed not to poll the endpoint
    if (not suspended())
    {
        return result::operation_in_progress;
    }
    // the completion is reported through ep_callback, either as cancelled, or as successful
    // if it completed before the cancellation took effect
    return cancel_ep(ep_in_handle());
}

c2usb::result app_base_function::receive_report(::hid::session& sess,
                                                const std::span<uint8_t>& data,
                                                ::hid::report::type type)
{
    if (!slot_.accepts(sess))
    {
        return result::connection_reset;
    }
    if ((type == report::type::OUTPUT) and ep_out_handle().valid())
    {
        // if has out ep, try to start receiving
        return receive_ep(ep_out_handle(), data);
    }
    {
        // otherwise save the buffer for control transfer
        slot_.rx_buffers[type] = data;
        return result::ok;
    }
}

void app_base_function::ep_callback(const transfer& xfer)
{
    if (slot_.get() == nullptr)
    {
        return;
    }

    if (xfer.endpoint() == ep_in_handle())
    {
        auto selector = report::selector(report::type::INPUT,
                                         app_.report_info().report_id_present ? *xfer.data() : 0);
        slot_.get()->send_report_callback(selector, xfer.get_result());
    }
    else if (xfer.endpoint() == ep_out_handle())
    {
        slot_.get()->set_report(report::type::OUTPUT,
                             std::span<const uint8_t>(xfer.data(), xfer.transferred_size()));
    }
}

void function::get_hid_descriptor(df::buffer& buffer) const
{
    auto* hid_desc = buffer.allocate<hid::descriptor::hid<1>>();
    hid_desc->bCountryCode = country_code();

    auto* report_subdesc = hid_desc->ClassDescriptors.data();
    report_subdesc->bDescriptorType = hid::descriptor::type::REPORT;
    report_subdesc->wItemLength = app_.report_info().descriptor.size();
}

void function::describe_config(const config::interface& iface, uint8_t if_index,
                               df::buffer& buffer) const
{
    auto* iface_desc = buffer.allocate<standard::descriptor::interface>();

    get_hid_descriptor(buffer);

    iface_desc->bInterfaceNumber = if_index;
    iface_desc->bInterfaceClass = CLASS_CODE;
    iface_desc->bInterfaceSubClass = uint8_t(protocol_mode() != boot_protocol_mode::NONE);
    iface_desc->bInterfaceProtocol = static_cast<uint8_t>(protocol_mode());
    iface_desc->iInterface = name_istring();
    iface_desc->bNumEndpoints = describe_endpoints(iface, buffer);
    assert((iface.endpoints()[0].address().direction() == direction::IN) and
           ((1 == iface_desc->bNumEndpoints) or
            ((2 == iface_desc->bNumEndpoints) and
             (iface.endpoints()[1].address().direction() == direction::OUT))));
}

void function::get_descriptor(message& msg) const
{
    switch (static_cast<hid::descriptor::type>(msg.request().wValue.high_byte()))
    {
    case hid::descriptor::type::HID:
        get_hid_descriptor(msg.buffer());
        return msg.send_buffer();

    case hid::descriptor::type::REPORT:
        return msg.send_data(app_.report_info().descriptor.to_span());

    default:
        return msg.reject();
    }
}

void function::control_setup_request(message& msg, const config::interface& iface)
{
    using namespace standard::interface;
    using namespace hid::control;
    static constexpr uint8_t idle_rate_ms_multiplier = 4;

    if ((slot_.get() == nullptr) and (msg.request() != SET_PROTOCOL) and
        (msg.request() != GET_PROTOCOL))
    {
        /* All tested hosts send at least one of these requests at the beginning:
         * - GET_DESCRIPTOR(REPORT)
         * - SET_IDLE
         * - SET_PROTOCOL
         * So start the application on the first of these (instead of
         * at the function start, which doesn't tolerate longer lasting application init). */
        app_base_function::start(iface, ::hid::boot::mode::NONE);
    }

    auto value_lb = msg.request().wValue.low_byte();
    switch (msg.request())
    {
    case GET_DESCRIPTOR:
        return get_descriptor(msg);

    case GET_REPORT:
        if (auto sel = report::selector(msg.request().wValue);
            magic_enum::enum_contains<report::type>(sel.type()))
        {
            if (auto data = slot_.get()->get_report(
                    sel, std::span<uint8_t>(msg.buffer().begin(), msg.buffer().max_size()));
                !data.empty())
            {
                return msg.send_data(data);
            }
        }
        return msg.reject();

    case SET_REPORT:
        if (auto type = static_cast<report::type>(msg.request().wValue.high_byte());
            (type == report::type::FEATURE) or (type == report::type::OUTPUT))
        {
            // if the OUT endpoint is available, the app buffer is dedicated to receiving through it
            bool allow_app_buffer =
                (type == report::type::FEATURE) or (not ep_out_handle().valid());

            // the application provided buffer is preferred
            if (auto& buffer = slot_.rx_buffers[type];
                allow_app_buffer and (buffer.size() >= msg.request().wLength))
            {
                return msg.receive_data(buffer);
            }
            if (msg.buffer().max_size() >= msg.request().wLength)
            {
                // otherwise use the control transfer buffer
                return msg.receive_to_buffer();
            }
        }
        return msg.reject();

    case GET_PROTOCOL:
        return msg.send_value(
            protocol((slot_.get() != nullptr) ? slot_.get()->protocol() : protocol::REPORT));

    case SET_PROTOCOL:
        return set_protocol(msg, iface);

    case GET_IDLE:
        assert(slot_.get() != nullptr);
        return msg.send_value( // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
            static_cast<uint8_t>(slot_.get()->get_idle(value_lb, idle_rate_ms_multiplier)));

    case SET_IDLE:
        assert(slot_.get() != nullptr); // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
        return msg.set_reply(slot_.get()->set_idle(value_lb, msg.request().wValue.high_byte(),
                                                idle_rate_ms_multiplier));

    default:
        return msg.reject();
    }
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static): uses members with boot protocol
void function::set_protocol(message& msg, [[maybe_unused]] const config::interface& iface)
{
#if CONFIG_C2USB_HID_BOOT_PROTOCOL
    auto prot = static_cast<protocol>(msg.request().wValue.low_byte());
    if (magic_enum::enum_contains(prot) and
        ((protocol_mode() != boot_protocol_mode::NONE) or (prot == protocol::REPORT)))
    {
        auto boot_prot =
            (prot == ::hid::protocol::BOOT) ? protocol_mode() : ::hid::boot::mode::NONE;
        if ((slot_.get() == nullptr) or (slot_.get()->boot_protocol() != boot_prot))
        {
            app_base_function::start(iface, boot_prot);
        }
        return msg.confirm();
    }
#endif
    return msg.reject();
}

void function::control_data_complete(message& msg, [[maybe_unused]] const config::interface& iface)
{
    using namespace standard::interface;
    using namespace hid::control;

    switch (msg.request())
    {
    case SET_REPORT:
    {
        auto type = static_cast<report::type>(msg.request().wValue.high_byte());
        auto data = msg.data().to_span();
        if (data.data() == slot_.rx_buffers[type].data())
        {
            slot_.rx_buffers[type] = {};
        }
        if (slot_.get() == nullptr)
        {
            // the session was stopped during the data stage
            return msg.reject();
        }
        slot_.get()->set_report(type, msg.data().to_span());
        break;
    }
    default:
        break;
    }

    return msg.confirm();
}

void string_function::send_string(uint8_t rel_index, string_message& smsg)
{
    if (is_named())
    {
        if (rel_index == 0)
        {
            smsg.send_string(name());
            return;
        }
        rel_index--;
    }
    const auto* extra_str = extra_strings_[rel_index];
    if (extra_str != nullptr)
    {
        smsg.send_string(extra_str);
        return;
    }
    smsg.reject();
}

} // namespace usb::df::hid
