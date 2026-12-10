// SPDX-License-Identifier: MPL-2.0
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include "usb/serial_buffer.hpp"

namespace usb
{
void serial_tx_buffer::stop_consume(bool sent)
{
    modify(
        [sent](state& st)
        {
            if (st.consuming == 0)
            {
                return false;
            }
            st.consuming = 0;
            if (sent)
            {
                st.pop_front();
            }
            return true;
        });
}

std::optional<std::span<const uint8_t>> serial_tx_buffer::write(const uint8_t* data, size_t* length)
{
    size_type written{};
    auto [prev, next] = modify(
        [&](state& st)
        {
            const bool idle = st.consuming == 0;
            // append to the front only while it isn't started and nothing is queued behind it
            const bool to_front = idle and (st.back_length == 0) and (st.front_length < size());
            const size_type pos = to_front ? st.front_length : st.back_length;
            written = std::min(size() - pos, *length);
            // the copy lands past the published data, and outside of the span in flight,
            // so it's harmless when the update is retried
            std::copy_n(data, written, &buffer_of(to_front ? st.front : (st.front ^ 1U))[pos]);
            if (to_front)
            {
                st.front_length = static_cast<uint32_t>(pos + written);
            }
            else
            {
                st.back_length = static_cast<uint32_t>(pos + written);
            }
            // with no transfer in flight, the producer starts the front side,
            // even if nothing fit in (when a cancelled transfer left both sides full)
            st.consuming = (idle and (st.front_length == 0)) ? 0 : 1;
            return (written != 0) or (idle and (st.consuming != 0));
        });
    *length = written;
    if ((prev.consuming == 0) and (next.consuming != 0))
    {
        return front_data(next);
    }
    // the consumer starts the queued data when the front completes
    return std::nullopt;
}

std::optional<std::span<const uint8_t>>
serial_tx_buffer::advance(const std::span<const uint8_t>& data, bool needs_zlp)
{
    bool zlp = false;
    auto [prev, next] = modify(
        [&](state& st)
        {
            if (st.consuming == 0)
            {
                // no transfer in flight, nothing to complete
                return false;
            }
            if (needs_zlp and not data.empty() and (st.back_length == 0))
            {
                // keep the front side consumed until the ZLP completes,
                // data written meanwhile is started after it
                zlp = true;
                return false;
            }
            st.pop_front();
            st.consuming = (st.front_length != 0) ? 1 : 0;
            return true;
        });
    assert(prev.consuming != 0);
    if (zlp)
    {
        return data.subspan(data.size());
    }
    if (next.consuming != 0)
    {
        return front_data(next);
    }
    return std::nullopt;
}

void serial_rx_buffer::discard()
{
    consume_pos_.store(0);
    for (auto& pos : produce_pos_)
    {
        // an armed side stays armed, the data published after it is loaded is kept
        for (size_type produced = pos.load(); produced != ARMED;)
        {
            if (pos.compare_exchange_weak(produced, 0))
            {
                break;
            }
        }
    }
}

serial_rx_buffer::size_type serial_rx_buffer::read(uint8_t* data, size_type length)
{
    auto consume_pos = consume_pos_.load();
    size_type consume_idx = consume_pos >= size() ? 1 : 0;
    auto produce_pos = produce_pos_[consume_idx].load();
    if (not has_data(produce_pos))
    {
        consume_idx = size_type{1} - consume_idx;
        produce_pos = produce_pos_[consume_idx].load();
        if (not has_data(produce_pos))
        {
            return 0;
        }
        consume_pos = consume_idx * size();
    }

    size_type readable = std::min(produce_pos - consume_pos, length);
    auto readable_data = std::span<uint8_t>{buffer(), size() * 2}.subspan(consume_pos, readable);
    std::ranges::copy(readable_data, data);
    consume_pos += readable;
    if (consume_pos == produce_pos)
    {
        consume_pos = (size_type{1} - consume_idx) * size();
        produce_pos_[consume_idx].store(0);
    }
    consume_pos_.store(consume_pos);
    return readable;
}

} // namespace usb
