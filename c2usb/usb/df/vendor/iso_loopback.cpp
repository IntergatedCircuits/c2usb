// SPDX-License-Identifier: MPL-2.0
#include "usb/df/vendor/iso_loopback.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/function.hpp"
#include "usb/df/message.hpp"
#include "usb/endpoint.hpp"
#include "usb/standard/descriptors.hpp"

namespace usb::df::loopback
{
bool packet_queue::push(const std::span<const uint8_t>& packet)
{
    const auto after = next(write_);
    const auto space = slot(write_);
    if ((after == read_) or (packet.size() > space.size()))
    {
        return false;
    }
    std::ranges::copy(packet, space.begin());
    sizes_[write_] = static_cast<size_type>(packet.size());
    write_ = after;
    return true;
}

packet_queue::size_type packet_queue::pop(const std::span<uint8_t>& space)
{
    if (read_ == write_)
    {
        return 0;
    }
    const auto size = static_cast<size_type>(std::min<size_t>(sizes_[read_], space.size()));
    std::copy_n(slot(read_).begin(), size, space.begin());
    read_ = next(read_);
    return size;
}

void iso_function_base::out_stream::consume(const std::span<const uint8_t>& data)
{
    if (not data.empty() and not queue_.push(data))
    {
        dropped_.store(dropped() + 1U, std::memory_order_relaxed);
    }
}

iso_function_base::iso_function_base(const char_t* name, const std::span<uint8_t>& out_memory,
                                     const std::span<uint8_t>& in_memory,
                                     const std::span<packet_queue::size_type>& queue_sizes,
                                     const std::span<uint8_t>& queue_data)
    : named_function(name),
      queue_(queue_sizes, queue_data),
      out_(out_memory, queue_),
      in_(in_memory, queue_)
{}

config::elements<3> iso_function_base::config_entry(endpoint::address out_ep_addr,
                                                    endpoint::address in_ep_addr,
                                                    uint16_t packet_size, uint8_t interval,
                                                    uint8_t additional_transactions)
{
    using endpoint::isochronous::sync;
    using endpoint::isochronous::usage;
    assert((out_ep_addr.direction() == direction::OUT) and
           (in_ep_addr.direction() == direction::IN));
    return config::to_elements({
        config::interface(*this, 0, ALT_SETTINGS, true),
        config::endpoint(config::endpoint::isochronous(out_ep_addr, packet_size, sync::NONE,
                                                       usage::DATA, interval,
                                                       additional_transactions),
                         out_),
        config::endpoint(config::endpoint::isochronous(in_ep_addr, packet_size, sync::NONE,
                                                       usage::DATA, interval,
                                                       additional_transactions),
                         in_),
    });
}

uint16_t iso_function_base::max_packet_size(const config::endpoint& ep, uint8_t alt_setting)
{
    if (alt_setting == ALT_SETTINGS)
    {
        return ep.max_packet_size();
    }
    // 1: a quarter, 2: a half
    return static_cast<uint16_t>(((ep.packet_size() * alt_setting) / 4U) & ~3U);
}

void iso_function_base::describe_config(const config::interface& iface, uint8_t if_index,
                                        df::buffer& buffer) const
{
    for (uint8_t alt = 0; alt < iface.alt_setting_count(); ++alt)
    {
        auto* desc = buffer.allocate<standard::descriptor::interface>();
        desc->bInterfaceNumber = if_index;
        desc->bAlternateSetting = alt;
        desc->bInterfaceClass = 0xff;
        desc->iInterface = name_istring();
        // isochronous endpoints mustn't take bandwidth in setting 0
        desc->bNumEndpoints = (alt == 0) ? 0 : describe_endpoints(iface, buffer, alt);
    }
}

void iso_function_base::enable(const config::interface& iface, uint8_t alt_sel)
{
    alt_setting_ = alt_sel;
    if (alt_sel != 0)
    {
        // the packets of another setting may be too large
        queue_.clear();
        open_streams(iface.endpoints(), ephs_, alt_sel);
    }
}

void iso_function_base::disable([[maybe_unused]] const config::interface& iface)
{
    close_streams(ephs_);
    alt_setting_ = 0;
}

void iso_function_base::sof_callback(const config::interface& iface, uint32_t ticks)
{
    forward_sof(iface, ticks);
}

uint8_t iso_function_base::get_alt_setting([[maybe_unused]] const config::interface& iface) const
{
    return alt_setting_;
}

} // namespace usb::df::loopback
