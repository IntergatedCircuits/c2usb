// SPDX-License-Identifier: MPL-2.0
#include "usb/df/device.hpp"
#include <cassert>
#include <cstdint>
#include <span>
#include <variant>
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/function.hpp"
#include "usb/endpoint.hpp"
#include "usb/standard/descriptors.hpp"
#include "usb/standard/requests.hpp"
#include <string_view>


namespace usb::df
{
const config::power* device::power_config() const
{
    return configured() ? &mac_.active_config().info() : nullptr;
}

void device::on_power_state_change(usb::power::state new_state)
{
    if ((new_state == usb::power::state::L3_OFF) and configured())
    {
        set_configuration({}, event::POWER_STATE_CHANGE);
    }
    else
    {
        const auto config = mac_.active_config();
        for (const auto& iface : config.interfaces())
        {
            if (iface.primary())
            {
                iface.function().power_state_change(new_state, mac_.std_status().remote_wakeup);
            }
        }
        delegate_power_event(event::POWER_STATE_CHANGE);
    }
}

void device::on_detach()
{
    if (configured())
    {
        set_configuration({}, event::NONE);
    }
}

void device::on_bus_reset(event ev)
{
    if (configured())
    {
        set_configuration({}, ev);
    }
    else if (ev != event::NONE)
    {
        delegate_power_event(ev);
    }
    extension_.bus_reset(*this);
}

void device::on_control_setup(message& msg)
{
    using namespace usb::control;

    switch (msg.request().recipient())
    {
    case request::recipient::DEVICE:
        return device_setup_request(msg);

    case request::recipient::INTERFACE:
        return interface_control(msg, &function::handle_control_setup);

    case request::recipient::ENDPOINT:
        return endpoint_setup_request(msg);

    default:
        return msg.reject();
    }
}

void device::on_control_data(message& msg)
{
    using namespace usb::control;

    switch (msg.request().recipient())
    {
    case request::recipient::DEVICE:
        if (msg.request().type() == request::type::STANDARD)
        {
            return msg.confirm();
        }
        if (extension_.control_data(*this, msg))
        {
            return;
        }
        return msg.reject();

    case request::recipient::INTERFACE:
        return interface_control(msg, &function::handle_control_data);

    case request::recipient::ENDPOINT:
    default:
        // endpoint recipient don't deal with received data,
        // nor do they need steps after sending data
        return msg.confirm();
    }
}

void device::interface_control(message& msg,
                               void (function::*handler)(message&, const config::interface&))
{
    const auto config = mac_.active_config();
    const auto& ifaces = config.interfaces();
    const auto& iface = ifaces[msg.request().wIndex.low_byte()];
    if (iface.valid())
    {
        return (iface.function().*handler)(msg, iface);
    }

    return msg.reject();
}

void device::endpoint_setup_request(message& msg)
{
    endpoint::address addr{msg.request().wIndex.low_byte()};

    if (addr.number() == 0)
    {
        // EP0 is not part of any configuration, so no function owns it
        if (msg.request() == standard::endpoint::GET_STATUS)
        {
            // the control endpoint is never reported as halted
            return msg.send_value(standard::endpoint::status{});
        }
        return msg.reject();
    }

    const auto& ep = mac_.ep_address_to_config(addr);
    if (ep.valid())
    {
        return ep.interface().function().handle_control_setup(msg, mac_.ep_config_to_handle(ep));
    }

    return msg.reject();
}

void device::set_address(message& msg) const
{
    if (not configured() and (msg.request().wIndex == 0) and (msg.request().wLength == 0) and
        (msg.request().wValue.low_byte() < 0x80))
    {
        // this request must be handled after the status stage
        // implemented by the MAC independently, as different controllers need different timing
        // (e.g. ASAP, timely, none)
        return msg.confirm();
    }

    return msg.reject();
}

void device::set_configuration(config::view config, event ev)
{
    // reverse order to ensure consistency
    const auto old_config = mac_.active_config();
    for (const auto& iface : old_config.interfaces().reverse())
    {
        iface.function().deinit(iface);
    }

    mac_.set_config(config);
    delegate_power_event(ev | event::CONFIGURATION_CHANGE);

    for (const auto& iface : config.interfaces())
    {
        iface.function().init(iface, &mac_);
    }
}

void device::set_configuration(message& msg)
{
    uint8_t config_index = msg.request().wValue.low_byte();
    config::view config;

    if (config_index == 0)
    {
        config = {};
    }
    else
    {
        config = configs_by_speed(bus_speed())[config_index - 1];
        if (not config.valid())
        {
            // invalid index
            return msg.reject();
        }
    }

    set_configuration(config);

    return msg.confirm();
}

void device::get_configuration(message& msg) const
{
    if (configured())
    {
        uint8_t config_index = 0;
        auto configset = configs_by_speed(bus_speed());
        for (auto config : configset)
        {
            config_index++;
            if (config == mac_.active_config())
            {
                return msg.send_value(config_index);
            }
        }
        assert(false);
    }
    return msg.send_value(0);
}

bool device::set_hs_feature(message& msg)
{
    using namespace standard::device;
    if ((msg.request().wValue == feature::TEST_MODE) and (bus_speed() == usb::speed::HIGH) and
        (msg.request().wIndex.low_byte() == 0)) [[unlikely]]
    {
        // just as set_address, this request must be handled after the status stage
        // implemented by the MAC independently
        msg.set_reply(mac_.setup_test_mode(msg.request().wIndex.high_byte()));
        return true;
    }
    return false;
}

void device::device_setup_request(message& msg)
{
    using namespace standard::device;

    if (msg.request().type() == usb::control::request::type::STANDARD)
    {
        switch (msg.request())
        {
        case GET_DESCRIPTOR:
            return get_descriptor(msg);

        case SET_ADDRESS:
            return set_address(msg);

        case SET_CONFIGURATION:
            return set_configuration(msg);

        case GET_CONFIGURATION:
            return get_configuration(msg);

        case GET_STATUS:
            return get_status(msg);

        case SET_FEATURE:
            if (set_speed_dependent_feature(msg)) [[unlikely]]
            {
                return;
            }
            [[fallthrough]];
        case CLEAR_FEATURE:
            if (msg.request().wValue == feature::REMOTE_WAKEUP)
            {
                mac_.set_remote_wakeup(msg.request() == SET_FEATURE);
                return msg.confirm();
            }
            return msg.reject();

        default:
            return msg.reject();
        }
    }
    if (extension_.control_setup_request(*this, msg))
    {
        return;
    }
    return msg.reject();
}

void device::get_string_descriptor(message& msg) const
{
    istring index = msg.request().wValue.low_byte();
    if (index == 0)
    {
        return msg.send_data(language_id_provider<char_t>::descriptor());
    }

    auto& smsg = msg.to_string_message();
    // extensions might handle invalid language_id, first pass through them
    if (extension_.send_owned_string(*this, index, smsg))
    {
        // nothing more to do
        return;
    }
    if (smsg.language_id() == 0)
    {
        // Windows MSOS 1.0 abusing the string descriptor interface
        // index is 0xEE, which might be assigned to a function / config
        return smsg.reject();
    }
    if (index < istr_config_base())
    {
        return get_function_string(index, smsg);
    }
    if (index < ISTR_GLOBAL_BASE)
    {
        return get_config_string(index, smsg);
    }
    if (index == ISTR_VENDOR_NAME)
    {
        return smsg.send_string(product_info_.vendor_name);
    }
    if (index == ISTR_PRODUCT_NAME)
    {
        return smsg.send_string(product_info_.product_name);
    }
    if (index == ISTR_SERIAL_NUMBER)
    {
        auto serial_number = product_info_.serial_number();
        if (auto* serial_str = std::get_if<std::string_view>(&serial_number))
        {
            return smsg.send_string(*serial_str);
        }
        if (auto* serial_span = std::get_if<std::span<const uint8_t>>(&serial_number))
        {
            return smsg.send_as_hex_string(*serial_span);
        }
    }
    return smsg.reject();
}

void device::assign_function_istrings()
{
    const auto ss = speeds();
    for (speed sp : ss)
    {
        configs_by_speed(sp).for_all(&function::free_string_index);
    }

    istring index = 1;
    extension_.assign_istrings(*this, &index);

    for (speed sp : ss)
    {
        configs_by_speed(sp).for_all(&function::allocate_string_index, &index);
    }
    assert(index < istr_config_base());
}

void device::get_function_string(istring index, string_message& smsg) const
{
    for (speed sp : speeds())
    {
        if (configs_by_speed(sp).until_any(&function::send_owned_string, index, smsg))
        {
            return;
        }
    }
    return smsg.reject();
}

void device::get_config_string(istring index, string_message& smsg) const
{
    const auto ss = speeds();
    index -= istr_config_base();
    speed sp = ss.at(index / max_config_count());
    auto config = configs_by_speed(sp)[index % max_config_count()];
    if (config.info().name() != nullptr)
    {
        return smsg.send_string(config.info().name());
    }
    return smsg.reject();
}

usb::istring device::get_config_istring(uint8_t config_index, usb::speed speed) const
{
    const auto ss = speeds();
    istring istr_config = config_index;
    istr_config += ss.offset(speed) * max_config_count();
    istr_config += istr_config_base();
    return istr_config;
}

void device::get_config_descriptor(message& msg, usb::speed speed) const
{
    uint8_t config_index = msg.request().wValue.low_byte();

    auto config = configs_by_speed(speed)[config_index];
    if (not config.valid())
    {
        return msg.reject();
    }

    auto* config_desc = msg.buffer().allocate<standard::descriptor::configuration>();

    // either CONFIGURATION or OTHER_SPEED_CONFIGURATION
    config_desc->bDescriptorType = msg.request().wValue.high_byte();
    // offset by 1 so SET_CONFIGURATION 0 can clear any configuration
    config_desc->bConfigurationValue = 1 + config_index;

    // configuration specific information
    config_desc->bMaxPower = config.info().desc_max_power();
    config_desc->bmAttributes = config.info().desc_attributes();
    if (config.info().name() != nullptr)
    {
        config_desc->iConfiguration = get_config_istring(config_index, speed);
    }

    // the functions fill out their own parts of the descriptor
    for (const config::interface& iface : config.interfaces())
    {
        iface.function().describe_config(iface, config_desc->bNumInterfaces, msg.buffer());
        config_desc->bNumInterfaces++;
    }

    config_desc->wTotalLength = msg.buffer().used_length();

    return msg.send_buffer();
}

void device::get_device_descriptor(message& msg) const
{
    auto* dev_desc = msg.buffer().allocate<standard::descriptor::device>();

    dev_desc->bcdUSB = usb_spec_version();
    dev_desc->bMaxPacketSize = mac_.control_ep_max_packet_size(bus_speed());
    dev_desc->bNumConfigurations = configs_by_speed(bus_speed()).size();

    dev_desc->idVendor = product_info_.vendor_id;
    dev_desc->idProduct = product_info_.product_id;
    dev_desc->bcdDevice = product_info_.product_version;

    // serial number is optional, the others are mandatory
    if (product_info_.has_serial_number())
    {
        dev_desc->iSerialNumber = ISTR_SERIAL_NUMBER;
    }
    assert(product_info_.vendor_name != nullptr);
    dev_desc->iManufacturer = ISTR_VENDOR_NAME;
    assert(product_info_.product_name != nullptr);
    dev_desc->iProduct = ISTR_PRODUCT_NAME;

    return msg.send_buffer();
}

void device::get_device_qualifier_descriptor(message& msg, usb::speed speed) const
{
    auto* dq_desc = msg.buffer().allocate<standard::descriptor::device_qualifier>();

    dq_desc->bcdUSB = usb_spec_version();
    dq_desc->bMaxPacketSize = mac_.control_ep_max_packet_size(speed);
    dq_desc->bNumConfigurations = configs_by_speed(speed).size();

    return msg.send_buffer();
}

void device::get_bos_descriptor(message& msg) const
{
    using namespace standard::descriptor;

    auto* bos_desc = msg.buffer().allocate<binary_object_store>();

    // the only mandatory device capability descriptor is the USB 2.0 extension
    auto* lpm_desc = msg.buffer().allocate<device_capability::usb_2p0_extension>();
    lpm_desc->bmAttributes = mac_.lpm_support();

    bos_desc->bNumDeviceCaps = 1 + extension_.bos_capabilities(*this, msg.buffer());
    bos_desc->wTotalLength = msg.buffer().used_length();

    return msg.send_buffer();
}

void device::get_descriptor(message& msg) const
{
    using namespace standard::descriptor;

    switch (type(msg.request().wValue.high_byte()))
    {
    case type::DEVICE:
        return get_device_descriptor(msg);

    case type::CONFIGURATION:
        return get_config_descriptor(msg, bus_speed());

    case type::STRING:
        return get_string_descriptor(msg);

    case type::BINARY_OBJECT_STORE:
        return get_bos_descriptor(msg);

    default:
        break;
    }

    return msg.reject();
}

void device::get_descriptor_dual_speed(message& msg) const
{
    using namespace standard::descriptor;
    auto alternative_speed = bus_speed() == speed::HIGH ? speed::FULL : speed::HIGH;

    switch (type(msg.request().wValue.high_byte()))
    {
    case type::DEVICE_QUALIFIER:
        return get_device_qualifier_descriptor(msg, alternative_speed);

    case type::OTHER_SPEED_CONFIGURATION:
        return get_config_descriptor(msg, alternative_speed);

    default:
        return device::get_descriptor(msg);
    }
}

} // namespace usb::df
