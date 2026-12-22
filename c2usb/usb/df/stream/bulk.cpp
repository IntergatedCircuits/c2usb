// SPDX-License-Identifier: MPL-2.0
#include "usb/df/stream/bulk.hpp"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <tuple>
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/transfer.hpp"

namespace usb::df::stream
{
bulk::bulk(const std::span<uint8_t>& buffer, slot_index slot_count)
    : slot_count_(slot_count),
      ring_mask_(static_cast<uint8_t>((1U << (2U * slot_count)) - 1U)),
      slot_size_(divide(buffer, slot_count)),
      buffer_(buffer.data())
{
    assert(slot_count <= MAX_SLOTS);
}

void bulk::start()
{
    if (not eph_.load().valid())
    {
        // the endpoint couldn't be opened
        return;
    }
    modify([](state& st) { st.set(RUNNING); });
    resume();
}

void bulk::stop()
{
    // dropped first, so the cancellation is stale
    if (const auto prev = drop(false); prev.has(RUNNING) and prev.has(TOKEN))
    {
        std::ignore = mac_.load()->ep_cancel(eph_.load());
    }
}

void bulk::scrub()
{
    // TODO: use memset_explicit when using C++26
    std::memset(buffer_, 0, size_t{slot_size_} * slot_count_);
}

bulk::state bulk::drop(bool keep_running)
{
    return modify(
        [keep_running](state& st)
        {
            // READY (0b10) slots become FREE
            st.clear(0xAAU & ~(st.word << 1U));
            // the APP slot stays the application's until it lets go of it
            st.clear(STALE | APP_ACCESS | STARTED | DIRTY | HELD | ZLP);
            if (st.has(TOKEN))
            {
                st.set(STALE);
            }
            if (not keep_running)
            {
                st.clear(RUNNING);
            }
        });
}

void bulk::submit_slot(ep_handle eph, slot_index slot, size_type size, uint32_t session, bool keep,
                       bool completing)
{
    auto& port = *mac_.load();
    const transfer xfer{eph, slot_data(slot), size};
    const auto res = completing ? submit_next(port, xfer) : submit(port, xfer);
    if (res == result::ok)
    {
#ifndef NDEBUG
        dbg_unreported_.store(1);
#endif
        return;
    }
#ifndef NDEBUG
    dbg_unreported_.store(0);
#endif
    const auto prev = modify(
        [&](state& st)
        {
            if (not st.has(TOKEN) or (st.session() != session))
            {
                // reclaimed by the attach
                return false;
            }
            end_transfer(st, keep);
            return true;
        });
    // no retry is needed if the endpoint is closed or closing: the next start() submits
    if (prev and prev->has(RUNNING) and (res != result::connection_reset) and
        (res != result::operation_not_permitted) and (res != result::no_such_device))
    {
        on_retry_needed();
    }
}

void bulk::attach(mac& m, ep_handle eph, const config::endpoint& ep, uint8_t alt_setting)
{
    packet_size_ = max_packet_size(ep, alt_setting) & 0x7FFU;
    mac_.store(&m);
    if (eph_.load() != eph)
    {
        // The MAC drops the reports of the previous configuration's transfers, so reclaim the one
        // in flight. The new session keeps its submitter from releasing the token later.
        modify(
            [this](state& st)
            {
                st.word += SESSION;
                if (st.has(TOKEN))
                {
                    end_transfer(st, false);
                }
            });
#ifndef NDEBUG
        dbg_unreported_.store(0);
#endif
        eph_.store(eph);
    }
#ifndef NDEBUG
    assert((not in_flight() or (dbg_unreported_.load() <= LOST_REPORT_CLOSES)) and
           "the port never reported a transfer of this stream");
#endif
}

void bulk::detach()
{
    drop(false);
#ifndef NDEBUG
    if (const auto closes = dbg_unreported_.load(); in_flight() and (closes > 0))
    {
        dbg_unreported_.store(static_cast<uint8_t>(closes + 1));
    }
#endif
}

} // namespace usb::df::stream
