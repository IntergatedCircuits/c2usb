// SPDX-License-Identifier: MPL-2.0
#include "usb/df/class/cdc_ncm.hpp"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <tuple>
#include <utility>
#include "c2usb.hpp"
#include "usb/base.hpp"
#include "usb/class/cdc.hpp"
#include "usb/class/cdc_ncm_ntb.hpp"
#include "usb/df/class/cdc.hpp"
#include "usb/df/config.hpp"
#include "usb/df/function.hpp"
#include "usb/df/message.hpp"
#include "usb/df/stream/bulk.hpp"
#include "usb/df/transfer.hpp"
#include "usb/df/vendor/microsoft/os_extension.hpp"
#include <system_error>

namespace usb::df::cdc::ncm
{
void function::describe_config(const config::interface& iface, uint8_t if_index,
                               df::buffer& buffer) const
{
    if (iface.primary())
    {
        assert(iface.endpoints().size() == 1);

        struct ncm_desc_set
        {
            usb::cdc::descriptor::ethernet_networking enet{};
            usb::cdc::descriptor::network_control ncm{};
        };
        auto* iface_desc = get_base_functional_descriptors(ncm::class_info(), if_index, buffer);
        auto* ncm_descs = buffer.allocate<ncm_desc_set>();

        ncm_descs->enet.iMACAddress = to_istring(istring(is_named()));
        // ncm_descs->enet.wMaxSegmentSize = ethernet_networking::DEFAULT_MAX_SEGMENT_SIZE;

        ncm_descs->ncm.bmNetworkCapabilities.eth_packet_filter = true;
#if CONFIG_C2USB_NTB_IN_MAX_DG
        ncm_descs->ncm.bmNetworkCapabilities.ntb_input_size_8byte = true;
#endif
        iface_desc->bNumEndpoints = describe_endpoints(iface, buffer);
        assert((iface_desc->bNumEndpoints == 1) and
               (iface.endpoints()[0].address().direction() == direction::IN) and
               not iface.endpoints()[0].unused());
    }
    else
    {
        // first interface descriptor is for the inactive default behavior
        auto* iface_desc = buffer.allocate<standard::descriptor::interface>();
        iface_desc << ncm::data_class_info();
        iface_desc->bInterfaceNumber = if_index;

        // function is activated by setting alternate setting 1
        iface_desc = buffer.allocate<standard::descriptor::interface>();
        iface_desc << ncm::data_class_info();
        iface_desc->bInterfaceNumber = if_index;
        iface_desc->bAlternateSetting = 1;
        iface_desc->bNumEndpoints = describe_endpoints(iface, buffer);
        assert((iface_desc->bNumEndpoints == 2) and
               (iface.endpoints()[0].address().direction() == direction::OUT) and
               (iface.endpoints()[1].address().direction() == direction::IN));
    }
}

void function::send_string(uint8_t rel_index, string_message& smsg)
{
    // if function is named, other string indexes are offset
    if (rel_index == uint8_t(is_named()))
    {
        return smsg.send_as_hex_string(if_address_);
    }
    return named_function::send_string(rel_index, smsg);
}

uint8_t function::get_alt_setting(const config::interface& iface) const
{
    if (iface.primary())
    {
        return 0;
    }
    return uint8_t(get_state()) & uint8_t(state::ENABLED);
}

void function::get_msos2_subset([[maybe_unused]] const config::interface& iface,
                                uint8_t iface_index, df::buffer& buffer) const
{
    usb::df::microsoft::descriptors::msos2_function_compatible_id("WINNCM", iface_index, buffer);
}

void function::control_request(message& msg, const config::interface& iface)
{
    if (!iface.primary())
    {
        return msg.reject();
    }

#if 1 // TODO: test if this is needed
    notifications_.speed_change.wIndex = msg.request().wIndex;
    notifications_.connection.wIndex = msg.request().wIndex;
#endif

    using namespace usb::cdc::control;
    using namespace usb::cdc::ncm::ntb;

    switch (msg.request())
    {
    case GET_NTB_PARAMETERS:
    {
        auto* params = msg.buffer().allocate<parameters>();

        static_assert(NTB_SIZE == 16);
        params->bmNtbFormatsSupported.ntb16 = true;
        params->dwNtbInMaxSize = tx_.slot_size();
        params->wNdpInDivisor = sizeof(uint32_t);
        params->wNdpInAlignment = alignof(uint32_t);
        params->wNdpInPayloadRemainder = 0;
        params->dwNtbOutMaxSize = rx_.slot_size();
        params->wNdpOutDivisor = sizeof(uint32_t);
        params->wNdpOutAlignment = alignof(uint32_t);
        params->wNdpOutPayloadRemainder = 0;
        params->wNtbOutMaxDatagrams =
            static_cast<uint16_t>(ntb_layout::max_datagram_count(rx_.slot_size()));

        return msg.send_buffer();
    }

    case GET_NTB_INPUT_SIZE:
#if CONFIG_C2USB_NTB_IN_MAX_DG
    {
        auto* ntb_input = msg.buffer().allocate<input_size>();
        const auto limits = tx_.get_limits();
        ntb_input->dwNtbInMaxSize = limits.max_size;
        ntb_input->wNtbInMaxDatagrams = limits.max_datagrams;
        return msg.send_buffer();
    }
#else
        return msg.send_value(uint32_t{tx_.get_limits().max_size});
#endif

    case SET_NTB_INPUT_SIZE:
    {
        // applies from the next NTB on, see tx_stream::get_limits()
        auto limits = tx_.get_limits();
        const bool valid = limits.set(msg.data(), tx_.slot_size());
        if (valid)
        {
            tx_.set_limits(limits);
        }
        return msg.set_reply(valid);
    }

    case SET_ENET_PACKET_FILTER:
        // the filter isn't applied, but macOS may disable the data interface without this request
        return msg.confirm();

    default:
        return msg.reject();
    }
}

void function::enable(const config::interface& iface, uint8_t alt_sel)
{
    if (iface.primary())
    {
        open_notify_ep(iface);

        tx_.set_limits(tx_.default_limits());
    }
    else if (alt_sel != 0)
    {
        // data interface only enabled when alternate setting 1 is set;
        // its streams are started once the link is connected
        open_data_streams(iface);

        tx_.restart_sequence();
        notifying_.store(false);

        netif_.state_change(*this, state_.exchange(state::ENABLED), state::ENABLED);
    }
}

void function::disable(const config::interface& iface)
{
    if (iface.primary())
    {
        close_notify_ep();
        return;
    }
    if (auto old_state = state_.exchange(state::DISABLED); old_state != state::DISABLED)
    {
        tx_.stop();
        rx_.stop();
        netif_.state_change(*this, old_state, state::DISABLED);

        cancel_ep(ep_notify_handle());
    }
    close_data_streams();
}

void function::power_state_change(power::state power_state, [[maybe_unused]] bool remote_wake)
{
    if (power_state != power::state::L0_ON)
    {
        netif_.state_change(*this, state_.exchange(state::SUSPENDED), state::SUSPENDED);
    }
    else
    {
        state old_state = state::SUSPENDED;
        state new_state = state::DISABLED;
        // the data interface alt selector isn't stored explicitly,
        // instead deducted by checking that the EP is open
        if (not ep_out_handle().valid())
        {
            // new_state = state::DISABLED;
        }
        else if (tx_.running())
        {
            new_state = state::CONNECTED;
        }
        else
        {
            new_state = state::ENABLED;
        }
        if (state_.compare_exchange_strong(old_state, new_state))
        {
            netif_.state_change(*this, old_state, new_state);
        }
        retry_transfers();
    }
}

void function::handle_control_request(message& msg, ep_handle eph)
{
    if (handle_std_ep_request(msg, eph) == halt_change::CLEARED)
    {
        retry_transfers();
    }
}

c2usb::result function::connect()
{
    uint32_t bitrate = speed_to_bitrate(high_speed() ? usb::speed::HIGH : usb::speed::FULL);
    return connect(bitrate);
}

/// @brief  Claims the notifications for a link change.
/// @param  from: the state that the link is changed in
c2usb::result function::begin_link_change(state from)
{
    const auto current = get_state();
    if (current == state::DISABLED)
    {
        return std::errc::connection_reset;
    }
    if (current == state::SUSPENDED)
    {
        return std::errc::network_down;
    }
    if (current != from)
    {
        return std::errc::connection_already_in_progress;
    }
    if (notifying_.exchange(true))
    {
        return std::errc::device_or_resource_busy;
    }
    return c2usb::result::ok;
}

/// @brief  Sends the first @p size bytes of the notifications, or gives up the claim.
c2usb::result function::send_notifications(size_t size)
{
    // NOLINTNEXTLINE(*-type-reinterpret-cast)
    const auto result = notify(std::span(reinterpret_cast<const uint8_t*>(&notifications_), size));
    if (result != c2usb::result::ok)
    {
        notifying_.store(false);
    }
    return result;
}

c2usb::result function::connect(uint32_t bitrate)
{
    if (const auto result = begin_link_change(state::ENABLED); result != c2usb::result::ok)
    {
        return result;
    }

    // send two notifications in one go: speed change and connection
    // (built anew, as a disconnection overwrites the header of the first)
    notifications_.speed_change = usb::cdc::notification::speed_change{bitrate};
    notifications_.speed_change.wIndex = notifications_.connection.wIndex;
    notifications_.connection.wValue = 1;
    return send_notifications(sizeof(notifications_));
}

c2usb::result function::disconnect()
{
    if (const auto result = begin_link_change(state::CONNECTED); result != c2usb::result::ok)
    {
        return result;
    }

    notifications_.connection.wValue = 0;
    // send it from the start of the buffer, which is aligned for the transfer
    usb::cdc::notification::header& header = notifications_.speed_change;
    header = notifications_.connection;
    return send_notifications(sizeof(header));
}

c2usb::result function::allocate_datagram(size_t size, std::span<uint8_t>& dg)
{
    if (size < usb::cdc::ncm::DATAGRAM_MIN_LENGTH)
    {
        return std::errc::invalid_argument;
    }
    switch (get_state())
    {
    case state::CONNECTED:
        break;
    case state::SUSPENDED:
        return std::errc::network_down;
    default:
        return std::errc::not_connected;
    }
    const auto result = tx_.begin_write(size, dg);
    if (result == std::errc::message_size)
    {
        // doesn't fit in an empty NTB
        return std::errc::not_enough_memory;
    }
    return result;
}

c2usb::result function::commit_datagram(const std::span<uint8_t>& dg, bool hold)
{
    return tx_.end_write(dg, true, hold and tx_.fits_another(dg));
}

void function::discard_datagram()
{
    std::ignore = tx_.end_write({}, false);
}

void function::notify_ep_callback(const transfer& xfer)
{
    notifying_.store(false);
    if (not xfer.success())
    {
        // the state didn't change, but the netif needs to be updated that the change attempt failed
        auto state = get_state();
        netif_.state_change(*this, state, state);
        return;
    }
    if ((get_state() == state::DISABLED) or not ep_out_handle().valid())
    {
        // the data interface was disabled during the notification
        return;
    }

    const bool connected = notifications_.connection.wValue != 0;
    state old_state = connected ? state::ENABLED : state::CONNECTED;
    const state new_state = connected ? state::CONNECTED : state::ENABLED;
    if (connected)
    {
        rx_.start();
        tx_.start();
    }
    // while suspended, the state is only changed by the resume, which follows the streams
    const bool changed = state_.compare_exchange_strong(old_state, new_state);
    if (not connected)
    {
        tx_.stop();
        rx_.stop();
    }
    if (changed)
    {
        netif_.state_change(*this, old_state, new_state);
    }
}

std::span<const uint8_t> function::peek_datagram()
{
    while (true)
    {
        const auto received = rx_.front_space();
        if (received.empty())
        {
            // starts a reception if the last attempt failed
            rx_.resume();
            return {};
        }
        const bool advance = std::exchange(rx_advance_, false);
        if (rx_.newly_taken())
        {
            // to the first datagram
            rx_ntb_ = rx_ntb::open(received);
        }
        else if (advance)
        {
            rx_ntb_ = rx_ntb_->next();
        }
        if (rx_ntb_ == nullptr)
        {
            // the slot is fully processed, or invalid
            rx_.release();
            continue;
        }
        return rx_ntb_->datagram();
    }
}

void function::tx_stream::format_init([[maybe_unused]] slot_index slot,
                                      const std::span<uint8_t>& space)
{
    tx_ntb::create(space, get_limits(), sequence_.fetch_add(1));
}

std::span<uint8_t> function::tx_stream::format_allocate([[maybe_unused]] slot_index slot,
                                                        const std::span<uint8_t>& space,
                                                        size_t size)
{
    auto* ntb = &tx_ntb::in(space);
    if (ntb->empty() and not ntb->has_limits(space, get_limits()))
    {
        // the limits may have changed since it was started (e.g. by a discarded datagram)
        ntb = &tx_ntb::create(space, get_limits(), ntb->sequence());
    }
    return ntb->allocate_datagram(size);
}

void function::tx_stream::format_commit([[maybe_unused]] slot_index slot,
                                        const std::span<uint8_t>& space,
                                        const std::span<uint8_t>& written)
{
    tx_ntb::in(space).commit_datagram(written);
}

stream::bulk::size_type function::tx_stream::format_seal([[maybe_unused]] slot_index slot,
                                                         const std::span<uint8_t>& space)
{
    return static_cast<size_type>(tx_ntb::in(space).seal().size());
}

} // namespace usb::df::cdc::ncm
