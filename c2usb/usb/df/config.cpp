// SPDX-License-Identifier: MPL-2.0
#include "usb/df/config.hpp"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include "usb/df/stream/base.hpp"
#include "usb/endpoint.hpp"

using namespace usb::df;

// NOLINTBEGIN(*-type-reinterpret-cast)
namespace usb::df::config
{
interface_endpoint_view::reference interface_endpoint_view::operator[](size_t n) const
{
    assert(n < size());
    return *safe_ptr(n + 1);
}

endpoint::endpoint(const descriptor_type& desc, stream::base& stream)
    : stream_(&stream)
{
    // the stream variant has no room for the interval of interrupt endpoints
    assert(desc.bmAttributes.type != usb::endpoint::type::INTERRUPT);
    encode_core(desc);
    core_.variant = true;
    // isochronous: 1 to 16 (0 wraps around, and fails too), bulk: 0 or 1
    const bool iso = desc.bmAttributes.type == usb::endpoint::type::ISOCHRONOUS;
    const unsigned interval = desc.bInterval - unsigned(iso);
    assert(interval <= (iso ? 15U : 1U));
    core_.stream_interval = static_cast<uint8_t>(interval);
}

endpoint::descriptor_type endpoint::descriptor(uint16_t setting_max_packet_size,
                                               iso_attributes iso) const
{
    assert((static_cast<unsigned>(setting_max_packet_size) & 0x7FFU) <= packet_size());
    assert((static_cast<unsigned>(setting_max_packet_size) >> 11U) <= additional_transactions());
    if (type() != usb::endpoint::type::ISOCHRONOUS)
    {
        iso = {};
    }
    return {address(), setting_max_packet_size, type(), interval(), iso.sync, iso.usage};
}

endpoint::descriptor_type endpoint::descriptor(uint8_t alt_setting) const
{
    if (auto* const as_stream = stream()) [[unlikely]]
    {
        return descriptor(as_stream->max_packet_size(*this, alt_setting),
                          as_stream->iso_attributes_of(alt_setting));
    }
    return descriptor();
}

const config::interface& endpoint::interface() const
{
    const auto* itfptr = reinterpret_cast<const config::interface*>(this);
    do // NOLINT(*-avoid-do-while)
    {
        itfptr--;
    } while (not itfptr->valid());
    return *itfptr;
}

interface_view::reference interface_view::operator[](size_t n) const
{
    for (const auto& iface : *this)
    {
        if (n == 0)
        {
            return iface;
        }
        n--;
    }
    return *reinterpret_cast<pointer>(&footer());
}
// NOLINTEND(*-type-reinterpret-cast)

} // namespace usb::df::config
