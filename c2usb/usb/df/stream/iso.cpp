// SPDX-License-Identifier: MPL-2.0
#include "usb/df/stream/iso.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"

namespace usb::df::stream
{
iso::iso(const std::span<uint8_t>& memory)
    : memory_(memory.data()), buffer_size_(divide(memory, BUFFERS))
{}

void iso::check_underrun()
{
    // a close isn't a failure
    if (not in_flight() and (mac_ != nullptr) and is_open(*mac_, eph_))
    {
        underruns_.store(underruns() + 1U, std::memory_order_relaxed);
    }
}

void iso::resume()
{
    if ((mac_ == nullptr) or in_flight() or (queued_ == 0))
    {
        return;
    }
    const auto& next = queue_.front();
    in_flight_.store(true);
    if (submit(*mac_, transfer(eph_, next.data, next.size)) != result::ok)
    {
        in_flight_.store(false);
    }
}

/// @brief  Has the buffer served by the owner, then queues it.
void iso::push(uint8_t* data, const transfer* completed)
{
    // while closed it's only kept, attach() has each buffer served
    const auto size = (mac_ != nullptr) ? serve({data, limit_}, completed) : size_type{};
    assert(queued_ < BUFFERS);
    queue_[queued_++] = {.data = data, .size = size};
    // only if there was no spare, or its submit failed
    resume();
}

/// @brief  Takes the buffer in flight from the queue.
void iso::pop()
{
    in_flight_.store(false);
    std::ranges::copy(queue_.begin() + 1, queue_.end(), queue_.begin());
    --queued_;
}

void iso::complete(const transfer& xfer)
{
    const auto queued = std::span(queue_).first(queued_);
    if (std::ranges::find(queued, xfer.const_data(), &buffer::data) == queued.end())
    {
        if (queued_ < BUFFERS)
        {
            // the late report of a lost buffer
            push(xfer.data(), nullptr);
        }
        return;
    }
    if (not in_flight() or (xfer.const_data() != queue_.front().data))
    {
        return;
    }
    if (not xfer.success())
    {
        // Stays the next one to submit, but not here, as this may be the close, or a bus reset that
        // the MAC isn't told of yet.
        in_flight_.store(false);
        check_underrun();
        return;
    }
    pop();
    resume();
    check_underrun();
    push(xfer.data(), &xfer);
}

void iso::attach(mac& m, ep_handle eph, const config::endpoint& ep, uint8_t alt_setting)
{
    assert(mac_ == nullptr);
    assert(ep.type() == endpoint::type::ISOCHRONOUS);
    // wMaxPacketSize: the packet size, and the additional transactions in a microframe
    const unsigned mps = max_packet_size(ep, alt_setting);
    const unsigned payload = (mps & 0x7FFU) * (1U + ((mps >> 11U) & 3U));
    assert(payload <= buffer_size_);
    limit_ = static_cast<size_type>(std::min<unsigned>(payload, buffer_size_));

    // The MAC drops the reports of the previous configuration's transfers, so reclaim those.
    const bool reclaim = eph_ != eph;
    const uint8_t count = reclaim ? BUFFERS : queued_;
    mac_ = &m;
    eph_ = eph;
    queued_ = 0;
    for (uint8_t i = 0; i < count; ++i)
    {
        push(reclaim ? (memory_ + (size_t{buffer_size_} * i)) : queue_[i].data, nullptr);
    }
    check_underrun();
}

void iso::detach()
{
    mac_ = nullptr;
    if (in_flight())
    {
        // not reported by the close: lost until it is
        pop();
    }
}

} // namespace usb::df::stream
