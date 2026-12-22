// SPDX-License-Identifier: MPL-2.0
#include "usb/df/stream/bulk_in.hpp"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <tuple>
#include "c2usb.hpp"
#include "usb/df/transfer.hpp"

namespace usb::df::stream
{
inline void bulk_in::seal_full_slot(slot_index slot)
{
    // resume() leaves the slot alone while the producer accesses it
    length_[slot] = format_seal(slot, slot_space(slot));
    assert(length_[slot] > 0);
    modify(
        [slot](state& st)
        {
            if (not st.has(APP_ACCESS))
            {
                // dropped meanwhile
                return false;
            }
            st.set_slot(slot, READY);
            st.clear(STARTED | DIRTY | HELD);
            return true;
        });
}

result bulk_in::begin_write(size_t size, std::span<uint8_t>& space)
{
    space = {};
    while (true)
    {
        result res = result::ok;
        slot_index slot = NO_SLOT;
        state prev;
        modify(
            [&](state& st)
            {
                prev = st;
                res = st.has(RUNNING) ? result::ok : result::not_connected;
                slot = find(st, APP);
                if (st.has(RUNNING) and not st.has(STARTED))
                {
                    if (slot != NO_SLOT)
                    {
                        // dropped, its place in the ring may have changed
                        st.set_slot(slot, FREE);
                    }
                    slot = find(st, FREE);
                    if (slot == NO_SLOT)
                    {
                        res = result::resource_unavailable_try_again;
                    }
                    else
                    {
                        st.set_slot(slot, APP);
                        st.set(STARTED);
                    }
                }
                st.clear(APP_ACCESS);
                if (res == result::ok)
                {
                    st.set(APP_ACCESS);
                }
                return st.word != prev.word;
            });
        if (res != result::ok)
        {
            // a slot sealed below, or kept by a failed submit
            resume();
            return res;
        }
        if (not prev.has(STARTED))
        {
            format_init(slot, slot_space(slot));
        }
        space = format_allocate(slot, slot_space(slot), size);
        if (not space.empty())
        {
            return result::ok;
        }
        if (not prev.has(DIRTY))
        {
            std::ignore = end_write({}, false);
            return result::message_size;
        }
        seal_full_slot(slot);
    }
}

/// @brief  Takes the token for the next transfer, if there is one.
inline bool bulk_in::claim_next(state& st, claim& next) const
{
    if ((st.word & (RUNNING | TOKEN)) != RUNNING)
    {
        return false;
    }
    const auto head = st.head();
    const bool ready = st.slot(head) == READY;
    const bool assembled = (st.word & (DIRTY | APP_ACCESS | HELD)) == DIRTY;
    // the ZLP goes first if framed, otherwise last
    if (st.has(ZLP) and (framed_ or not(ready or assembled)))
    {
        st.clear(ZLP);
        next = {};
    }
    else if (ready)
    {
        st.set_slot(head, BUSY);
        next = {.slot = head};
    }
    else if (assembled)
    {
        // the slots are used in ring order, so without a READY one, the APP slot is the oldest
        assert(st.slot(head) == APP);
        st.set_slot(head, BUSY);
        st.clear(STARTED | DIRTY);
        next = {.slot = head, .seal = true};
    }
    else
    {
        return false;
    }
    st.take_token();
    return true;
}

result bulk_in::end_write(const std::span<uint8_t>& written, bool commit, bool hold)
{
    const bool has_data = commit and not written.empty();
    const uint32_t data_flags = hold ? (DIRTY | HELD) : DIRTY;
    slot_index full_slot = NO_SLOT;
    if (has_data)
    {
        // the slot is the producer's, even if it was dropped meanwhile
        const auto slot = find(load(), APP);
        const auto space = slot_space(slot);
        format_commit(slot, space, written);
        if (format_full(slot, space))
        {
            full_slot = slot;
            length_[slot] = format_seal(slot, space);
        }
    }
    // claims the next transfer in the same update
    const auto eph = eph_.load();
    claim next;
    bool claimed = false;
    const auto prev = modify(
        [&](state& st)
        {
            if (st.has(APP_ACCESS))
            {
                if (full_slot != NO_SLOT)
                {
                    st.set_slot(full_slot, READY);
                    st.clear(STARTED | DIRTY | HELD);
                }
                else if (has_data)
                {
                    st.word = (st.word & ~HELD) | data_flags;
                }
            }
            st.clear(APP_ACCESS);
            claimed = claim_next(st, next);
        });
    if (claimed)
    {
        submit_claimed(eph, next, prev.session(), false);
    }
    return prev.has(APP_ACCESS) ? result::ok : result::connection_reset;
}

size_t bulk_in::write(const std::span<const uint8_t>& data)
{
    std::span<uint8_t> space;
    if (data.empty() or (begin_write(data.size(), space) != result::ok))
    {
        return 0;
    }
    std::memcpy(space.data(), data.data(), space.size());
    // taken even if the stream was stopped meanwhile
    std::ignore = end_write(space);
    return space.size();
}

void bulk_in::submit_claimed(ep_handle eph, const claim& next, uint32_t session, bool completing)
{
    if (next.seal)
    {
        length_[next.slot] = format_seal(next.slot, slot_space(next.slot));
        assert(length_[next.slot] > 0);
    }
    submit_slot(eph, next.slot, (next.slot == NO_SLOT) ? size_type{0} : length_[next.slot], session,
                true, completing);
}

void bulk_in::resume()
{
    const auto eph = eph_.load();
    claim next;
    if (const auto prev = modify([&](state& st) { return claim_next(st, next); }))
    {
        submit_claimed(eph, next, prev->session(), false);
    }
}

void bulk_in::flush()
{
    modify([](state& st) { st.clear(HELD); });
    resume();
}

void bulk_in::complete(const transfer& xfer)
{
    const auto slot = completed_slot(xfer);
    if (not slot)
    {
        return;
    }
    const bool sent = (*slot != NO_SLOT) and xfer.success();
    const bool zlp = sent and xfer.needs_zlp(packet_size_) and (xfer.size() < zlp_limit());
    claim next;
    const auto prev = finish(
        xfer, xfer.stalled(),
        [&](state& st)
        {
            if (sent and not st.has(STALE))
            {
                st.clear(ZLP);
                st.set(zlp ? ZLP : 0);
            }
            return claim_next(st, next);
        },
        [&](ep_handle eph, uint32_t session) { submit_claimed(eph, next, session, true); });
    if (prev.has(TOKEN) and (*slot != NO_SLOT) and (prev.has(STALE) or not xfer.stalled()))
    {
        on_space();
    }
}

} // namespace usb::df::stream
