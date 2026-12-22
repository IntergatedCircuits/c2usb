// SPDX-License-Identifier: MPL-2.0
#include "usb/df/class/cdc_ncm.hpp"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include "c2usb.hpp"
#include "usb/base.hpp"
#include "usb/class/cdc.hpp"
#include "usb/class/cdc_ncm_ntb.hpp"
#include "usb/df/class/cdc.hpp"
#include "usb/df/config.hpp"
#include "usb/df/function.hpp"
#include "usb/df/message.hpp"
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
    notify_payload_.speed_change.wIndex = msg.request().wIndex;
    notify_payload_.connection.wIndex = msg.request().wIndex;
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
        params->dwNtbInMaxSize = ntb_in_.size();
        params->wNdpInDivisor = sizeof(uint32_t);
        params->wNdpInAlignment = alignof(uint32_t);
        params->wNdpInPayloadRemainder = 0;
        params->dwNtbOutMaxSize = ntb_out_.size();
        params->wNdpOutDivisor = sizeof(uint32_t);
        params->wNdpOutAlignment = alignof(uint32_t);
        params->wNdpOutPayloadRemainder = 0;
        params->wNtbOutMaxDatagrams = ntb_out_.max_datagram_count();

        return msg.send_buffer();
    }

    case GET_NTB_INPUT_SIZE:
#if CONFIG_C2USB_NTB_IN_MAX_DG
    {
        auto* ntb_input = msg.buffer().allocate<input_size>();
        ntb_input->dwNtbInMaxSize = ntb_in_.max_size;
        ntb_input->wNtbInMaxDatagrams = ntb_in_.dg_max_limit;
        return msg.send_buffer();
    }
#else
        return msg.send_value(ntb_in_.max_size);
#endif

    case SET_NTB_INPUT_SIZE:
        // TODO: guard against race with allocate / commit datagram
        return msg.set_reply(ntb_in_.set_input_size(msg.data()));

    default:
        return msg.reject();
    }
}

void function::enable(const config::interface& iface, uint8_t alt_sel)
{
    using namespace usb::cdc::ncm::ntb;

    if (iface.primary())
    {
        open_notify_ep(iface);

        // Set initial max IN NTB size
        ntb_in_.max_size = ntb_in_.size();
    }
    else if (alt_sel != 0)
    {
        // data interface only enabled when alternate setting 1 is set
        open_data_eps(iface);

        ntb_in_.reset();
        // an allocated datagram stays owned by the application,
        // commit_datagram() drops it if the reset moved the NTB's tail
        in_flags_.fetch_and(NTB_MANIPULATE_FLAG);
        in_flags_.fetch_or(NTB_CLEAR_TO_SEND_FLAG);

        ntb_out_.page = {};
        out_flags_.store(0);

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
        // TODO: clear more flags?
        in_flags_.fetch_and(flag_type(~NTB_CONNECTED_FLAG));
        netif_.state_change(*this, old_state, state::DISABLED);

        // abort the ongoing transfer before releasing its buffer
        cancel_ep(ep_in_handle());
        ntb_in_.disarm();
        out_flags_.store(0);

        cancel_ep(ep_notify_handle());
    }
    close_data_eps();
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
        else if ((in_flags_.load() & NTB_CONNECTED_FLAG) != 0)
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
        if (get_state() == state::CONNECTED)
        {
            try_send();
        }
    }
}

c2usb::result function::connect()
{
    uint32_t bitrate = in_ep_mps() > 64 // 64 is full speed maximum packet size
                           ? speed_to_bitrate(usb::speed::HIGH)
                           : speed_to_bitrate(usb::speed::FULL);
    return connect(bitrate);
}

c2usb::result function::connect(uint32_t bitrate)
{
    switch (get_state())
    {
    case state::DISABLED:
        return std::errc::connection_reset;
    case state::CONNECTED:
        return std::errc::connection_already_in_progress;
    case state::SUSPENDED:
        return std::errc::network_down;
    default:
        break;
    }
    if ((in_flags_.fetch_or(NTB_NOTIFY_FLAG) & NTB_NOTIFY_FLAG) != 0)
    {
        return std::errc::device_or_resource_busy;
    }

    // send two notifications in one go: speed change and connection
    notify_payload_.speed_change.DLBitRate = bitrate;
    notify_payload_.speed_change.ULBitRate = bitrate;
    notify_payload_.connection.wValue = 1;
    auto result = notify( // NOLINTNEXTLINE(*-type-reinterpret-cast)
        std::span(reinterpret_cast<const uint8_t*>(&notify_payload_), sizeof(notify_payload_)));
    if (result != c2usb::result::ok)
    {
        in_flags_.fetch_and(flag_type(~NTB_NOTIFY_FLAG));
    }
    return result;
}

c2usb::result function::disconnect()
{
    switch (get_state())
    {
    case state::DISABLED:
        return std::errc::connection_reset;
    case state::ENABLED:
        return std::errc::connection_already_in_progress;
    case state::SUSPENDED:
        return std::errc::network_down;
    default:
        break;
    }
    if ((in_flags_.fetch_or(NTB_NOTIFY_FLAG) & NTB_NOTIFY_FLAG) != 0)
    {
        return std::errc::device_or_resource_busy;
    }

    notify_payload_.connection.wValue = 0;
    auto result = notify(notify_payload_.connection);
    if (result != c2usb::result::ok)
    {
        in_flags_.fetch_and(flag_type(~NTB_NOTIFY_FLAG));
    }
    return result;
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
    if (int(size) > ntb_in_.max_datagram_size())
    {
        return std::errc::not_enough_memory;
    }
    // take ownership of the NTB being assembled, so it isn't finalized while it's written
    if ((in_flags_.fetch_or(NTB_MANIPULATE_FLAG) & NTB_MANIPULATE_FLAG) != 0)
    {
        // try_send() is finalizing it on another core, and signals tx_buffer_available()
        return std::errc::resource_unavailable_try_again;
    }
    dg = ntb_in_.allocate_datagram(size);
    if (dg.empty())
    {
        // the NTB is full: sending it frees it, which tx_buffer_available() signals
        release_assembly();
        return std::errc::resource_unavailable_try_again;
    }
    return c2usb::result::ok;
}

c2usb::result function::commit_datagram(const std::span<uint8_t>& dg)
{
    assert((in_flags_.load() & NTB_MANIPULATE_FLAG) != 0);

    c2usb::result result = c2usb::result::ok;
    // the data interface may have been reset since the allocation
    if ((get_state() != state::DISABLED) and (dg.data() == ntb_in_.tail()))
    {
        ntb_in_.commit_datagram(dg);
        in_flags_.fetch_or(NTB_PENDING_FLAG);
    }
    else
    {
        result = std::errc::connection_reset;
    }
    release_assembly();
    return result;
}

void function::discard_datagram()
{
    assert((in_flags_.load() & NTB_MANIPULATE_FLAG) != 0);
    release_assembly();
}

void function::release_assembly()
{
    // without a transfer in progress, send now, otherwise the transfer's completion sends
    if ((in_flags_.fetch_and(flag_type(~NTB_MANIPULATE_FLAG)) & NTB_CLEAR_TO_SEND_FLAG) != 0)
    {
        try_send();
    }
}

void function::try_send()
{
    bool buffer_freed = false;
    while (true)
    {
        // only the context that clears the clear to send flag may send
        auto flags = in_flags_.fetch_and(flag_type(~NTB_CLEAR_TO_SEND_FLAG));
        if ((flags & NTB_CLEAR_TO_SEND_FLAG) == 0)
        {
            // a transfer is in progress, its completion sends the next NTB
            break;
        }
        if ((flags & NTB_CONNECTED_FLAG) != 0)
        {
            // finalize the NTB being assembled, unless a datagram is being written into it
            if (not ntb_in_.armed() and ((flags & NTB_PENDING_FLAG) != 0) and
                ((in_flags_.fetch_or(NTB_MANIPULATE_FLAG) & NTB_MANIPULATE_FLAG) == 0))
            {
                ntb_in_.arm();
                constexpr auto armed_flags =
                    static_cast<flag_type>(NTB_MANIPULATE_FLAG | NTB_PENDING_FLAG);
                in_flags_.fetch_and(flag_type(~armed_flags));
                buffer_freed = true;
            }
            if (ntb_in_.armed() and (send_data(ntb_in_.armed_ntb()) == c2usb::result::ok))
            {
                break;
            }
        }
        // nothing was sent
        flags = in_flags_.fetch_or(NTB_CLEAR_TO_SEND_FLAG);
        // a datagram committed meanwhile saw no clear to send, so it's sent from here;
        // an armed NTB failed to send, it's retried by the next trigger (e.g. resume)
        if (((flags & NTB_CONNECTED_FLAG) == 0) or ((flags & NTB_PENDING_FLAG) == 0) or
            ((flags & NTB_MANIPULATE_FLAG) != 0) or ntb_in_.armed())
        {
            break;
        }
    }
    if (buffer_freed)
    {
        netif_.tx_buffer_available(*this);
    }
}

void function::notify_ep_callback(const transfer& xfer)
{
    if (xfer.success())
    {
        bool connected = notify_payload_.connection.wValue != 0;
        [[maybe_unused]] auto flags = in_flags_.fetch_xor(NTB_CONNECTED_FLAG | NTB_NOTIFY_FLAG);
        assert(((flags & NTB_NOTIFY_FLAG) != 0) and
               (((flags & NTB_CONNECTED_FLAG) == 0) == connected));
        if (not connected)
        {
            // abort the ongoing transfer before releasing its buffer
            cancel_ep(ep_in_handle());
            ntb_in_.disarm();
        }

        state old_state = connected ? state::ENABLED : state::CONNECTED;
        state new_state = connected ? state::CONNECTED : state::ENABLED;
        if (state_.compare_exchange_strong(old_state, new_state))
        {
            netif_.state_change(*this, old_state, new_state);
        }
        else
        {
            // function disabled during notification?
        }
        if (connected and not ntb_receive(0) and not ntb_receive(1))
        {
            assert(false and "Failed to start receiving on either buffer");
        }
    }
    else
    {
        [[maybe_unused]] auto flags = in_flags_.fetch_and(flag_type(~NTB_NOTIFY_FLAG));
        // the state didn't change, but the netif needs to be updated that the change attempt failed
        auto state = get_state();
        netif_.state_change(*this, state, state);
    }
}

void function::ep_in_callback(const transfer& xfer)
{
    if (xfer.endpoint() == ep_notify_handle())
    {
        notify_ep_callback(xfer);
        // send what was held back while connecting
        try_send();
        return;
    }
    if (xfer.endpoint() != ep_in_handle())
    {
        return;
    }
    if (xfer.success())
    {
        ntb_in_.disarm();
    }
    // a failed transfer's NTB stays armed, and is sent again
    auto flags = in_flags_.fetch_or(NTB_CLEAR_TO_SEND_FLAG);
    if ((flags & NTB_CONNECTED_FLAG) == 0)
    {
        return;
    }
    // send ZLP when necessary, and there is nothing else to send
    if (xfer.success() and not ntb_in_.armed() and ((flags & NTB_PENDING_FLAG) == 0) and
        (xfer.size() < ntb_in_.max_size) and xfer.needs_zlp(in_ep_mps()) and
        ((in_flags_.fetch_and(flag_type(~NTB_CLEAR_TO_SEND_FLAG)) & NTB_CLEAR_TO_SEND_FLAG) != 0))
    {
        if (send_data({}) == c2usb::result::ok)
        {
            return;
        }
        in_flags_.fetch_or(NTB_CLEAR_TO_SEND_FLAG);
    }
    try_send();
}

bool function::pop_datagram_from(page_type page, std::span<const uint8_t>& dg)
{
    const auto pending_flag = flags_by_page(NTB_PENDING_FLAG, page);
    const auto processing_flags = flags_by_page(NTB_PENDING_FLAG | NTB_MANIPULATE_FLAG, page);

    // only ep_out_callback() sets the pending flag, and only the consumer clears it,
    // the page may still be receiving without it
    if ((out_flags_.load() & pending_flag) == 0)
    {
        return false;
    }
    const auto manipulate_flag = flags_by_page(NTB_MANIPULATE_FLAG, page);
    if ((out_flags_.fetch_or(manipulate_flag) & manipulate_flag) == 0)
    {
        if (not usb::cdc::ncm::is_valid_ntb<NTB_SIZE>(ntb_out_.span(page)))
        {
            // invalid NTB, clear the processing flags for this page
            out_flags_.fetch_and(flag_type(~processing_flags));
            return false;
        }

        // first time accessing this NTB, set the header pointer to the beginning of the buffer
        ntb_out_.page = page;
        ntb_out_.set_header(ntb_out_.data(page));
    }

    // see if there is an unconsumed datagram available in the NTB
    dg = ntb_out_.pop_datagram();

    // TODO: add capability to check if the NTB is fully processed at the last datagram,
    // to speed up reception

    if (not dg.empty())
    {
        return true;
    }
    // NTB is fully processed or malformed
    out_flags_.fetch_and(flag_type(~processing_flags));
    return false;
}

std::span<const uint8_t> function::pop_datagram()
{
    // TODO: add protection against concurrent calls to this function?
    auto page = ntb_out_.page;

    std::span<const uint8_t> dg{};
    if (pop_datagram_from(page, dg))
    {
        return dg;
    }

    // at this point the current NTB is empty
    // switch to consuming the other NTB if available
    if (pop_datagram_from(other(page), dg))
    {
        ntb_receive(page);
    }
    else if (flag_type prev_flags = 0; out_flags_.compare_exchange_strong(
                 prev_flags, flags_by_page(NTB_RECEIVING_FLAG, page)))
    {
        // both NTBs are empty, initiate reception on the current page
        ntb_receive(page, true);
    }
    return dg;
}

bool function::ntb_receive(page_type page, bool raised_flag)
{
    if (get_state() != state::CONNECTED)
    {
        return false;
    }
    const flag_type rx_flag = flags_by_page(NTB_RECEIVING_FLAG, page);

    if (raised_flag or ((out_flags_.fetch_or(rx_flag) & NTB_ALL_RX_FLAGS) == 0))
    {
        if (auto result = receive_data({ntb_out_.data(page), ntb_out_.size()});
            result == c2usb::result::ok)
        {
            return true;
        }
    }
    out_flags_.fetch_and(flag_type(~rx_flag));
    return false;
}

void function::ep_out_callback(const transfer& xfer)
{
    auto page = page_type(xfer.data() == ntb_out_.data(1));
    if (get_state() != state::CONNECTED)
    {
        out_flags_.fetch_and(flag_type(~flags_by_page(NTB_RECEIVING_FLAG, page)));
        return;
    }
    if (xfer.success())
    {
        ntb_out_.length[page] = xfer.size();
        // the page is received: set its pending flag, and clear its receiving flag
        const auto pending_flag = flags_by_page(NTB_PENDING_FLAG, page);
        const auto receiving_flag = flags_by_page(NTB_RECEIVING_FLAG, page);
        auto flags = out_flags_.load();
        while (not out_flags_.compare_exchange_weak(
            flags, flag_type(static_cast<flag_type>(flags | pending_flag) &
                             static_cast<flag_type>(~receiving_flag))))
        {
        }

        // if the previous buffer is processed, pass the newly received
        if ((flags & flags_by_page(NTB_PENDING_FLAG, other(page))) == 0)
        {
            ntb_out_.page = page;
            // switch to the other page for receiving
            ntb_receive(other(page));
        }

        netif_.data_received(*this);
    }
    else
    {
        // repeat receiving
        ntb_receive(page, true);
    }
}

} // namespace usb::df::cdc::ncm
