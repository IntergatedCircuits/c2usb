// SPDX-License-Identifier: MPL-2.0
#include "usb/df/config.hpp"
#include <cassert>
#include <cstddef>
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

endpoint::descriptor_type endpoint::descriptor() const
{
    switch (type())
    {
    case usb::endpoint::type::ISOCHRONOUS:
    {
        auto desc = descriptor_type::isochronous(address(), max_packet_size(),
                                                 usb::endpoint::isochronous::sync::NONE,
                                                 usb::endpoint::isochronous::usage::DATA);
        desc.bInterval = interval();
        return desc;
    }
    case usb::endpoint::type::INTERRUPT:
        return descriptor_type::interrupt(address(), max_packet_size(), interval());
    default:
        return descriptor_type::bulk(address(), max_packet_size(), interval());
    }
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
