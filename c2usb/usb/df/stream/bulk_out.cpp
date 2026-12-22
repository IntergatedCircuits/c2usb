// SPDX-License-Identifier: MPL-2.0
#include "usb/df/stream/bulk_out.hpp"
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/stream/bulk.hpp"
#include "usb/df/transfer.hpp"

namespace usb::df::stream
{
std::span<const uint8_t> bulk_out::front()
{
    const auto st = load();
    if ((st.slot(st.head()) != APP) or not st.has(APP_ACCESS))
    {
        // nothing is held, or it was revoked by a stop
        release();
        const auto taken = modify(
            [](state& next)
            {
                if (next.slot(next.head()) != READY)
                {
                    return false;
                }
                next.set_slot(next.head(), APP);
                next.set(APP_ACCESS);
                return true;
            });
        if (not taken)
        {
            return {};
        }
        read_pos_ = 0;
        newly_taken_ = true;
    }
    const auto slot = front_slot();
    return slot_space(slot).first(length_[slot]).subspan(read_pos_);
}

void bulk_out::release()
{
    const auto released = modify(
        [this](state& st)
        {
            const auto slot = st.head();
            if (st.slot(slot) != APP)
            {
                return false;
            }
            st.set_slot(slot, FREE);
            st.set_head(next(slot));
            st.clear(APP_ACCESS);
            return true;
        });
    if (released)
    {
        resume();
    }
}

void bulk_out::consume(size_t size)
{
    const auto st = load();
    if (st.slot(st.head()) != APP)
    {
        return;
    }
    const auto slot = st.head();
    read_pos_ = static_cast<size_type>(std::min<size_t>(read_pos_ + size, length_[slot]));
    if (read_pos_ == length_[slot])
    {
        release();
    }
}

size_t bulk_out::read(const std::span<uint8_t>& data)
{
    const auto received = front();
    const size_t size = std::min(received.size(), data.size());
    if (size == 0)
    {
        return 0;
    }
    std::memcpy(data.data(), received.data(), size);
    consume(size);
    return size;
}

void bulk_out::discard()
{
    // bounded, as the host may keep sending
    for (slot_index i = 0; (i < slot_count()) and not front().empty(); ++i)
    {
        release();
    }
}

/// @brief  Takes the token to receive into the next free slot, if there is one.
inline bool bulk_out::claim_next(state& st, slot_index& slot) const
{
    if ((st.word & (RUNNING | TOKEN)) != RUNNING)
    {
        return false;
    }
    slot = find(st, FREE);
    if (slot == NO_SLOT)
    {
        return false;
    }
    st.set_slot(slot, BUSY);
    st.take_token();
    return true;
}

void bulk_out::resume()
{
    const auto eph = eph_.load();
    slot_index slot = NO_SLOT;
    if (const auto prev = modify([&](state& st) { return claim_next(st, slot); }))
    {
        submit_slot(eph, slot, slot_size(), prev->session(), false, false);
    }
}

void bulk_out::complete(const transfer& xfer)
{
    const auto slot = completed_slot(xfer);
    if (not slot)
    {
        return;
    }
    size_type size = 0;
    if (xfer.success() and not load().has(STALE))
    {
        size = std::min(on_received(*slot, xfer.to_span()), xfer.size());
        length_[*slot] = size;
    }
    slot_index next = NO_SLOT;
    const auto prev = finish(
        xfer, size > 0, [&](state& st) { return claim_next(st, next); },
        [&](ep_handle eph, uint32_t session)
        { submit_slot(eph, next, slot_size(), session, false, true); });
    if (prev.has(TOKEN) and (size > 0) and not prev.has(STALE))
    {
        on_data();
    }
}

void bulk_out::attach(mac& m, ep_handle eph, const config::endpoint& ep, uint8_t alt_setting)
{
    bulk::attach(m, eph, ep, alt_setting);
    // otherwise the controller may overrun the slot
    assert((slot_size() % packet_size_) == 0);
}

} // namespace usb::df::stream
