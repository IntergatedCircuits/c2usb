// SPDX-License-Identifier: MPL-2.0
#include "usb/df/config.hpp"
#include <cassert>
#include <cstddef>

using namespace usb::df;

// NOLINTBEGIN(*-type-reinterpret-cast)
namespace usb::df::config
{
interface_endpoint_view::reference interface_endpoint_view::operator[](size_t n) const
{
    assert(n < size());
    return *safe_ptr(n + 1);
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
