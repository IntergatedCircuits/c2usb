// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>

namespace usb
{
template <typename T, typename TSize = size_t>
class double_buffer
{
  public:
    using size_type = TSize;
    constexpr explicit double_buffer(const std::span<T>& space)
        : buffer_{space.data()}, size_{space.size() / 2}
    {}

  private:
    T* const buffer_{};
    const size_type size_{};

  protected:
    [[nodiscard]] T* buffer() const { return buffer_; }
    [[nodiscard]] T* buffer_of(size_type i) { return buffer_ + (i * size_); }
    [[nodiscard]] auto size() const { return size_; }
};

class serial_rx_buffer : public double_buffer<uint8_t>
{
    using base = double_buffer<uint8_t>;

  protected:
    using base::buffer;
    using base::buffer_of;
    using base::size;
    using base::size_type;

    /// @brief  The produce position of a side that is armed for receiving:
    ///         it holds no data, and it must not be armed again.
    static constexpr size_type ARMED = std::numeric_limits<size_type>::max();

    // NOLINTBEGIN(*-non-private-member-variables-in-classes)
    std::atomic<size_type> consume_pos_{0};
    /// 0: the side is free, ARMED: it is being received into,
    /// otherwise the end of its received data, as an offset from buffer()
    std::array<std::atomic<size_type>, 2> produce_pos_{};
    // NOLINTEND(*-non-private-member-variables-in-classes)

    /// @return the index of the side the span belongs to
    [[nodiscard]] size_type side_of(const std::span<uint8_t>& data) const
    {
        return (static_cast<size_type>(data.data() - buffer()) >= size()) ? 1 : 0;
    }
    /// @return true if the side holds received data
    [[nodiscard]] static bool has_data(size_type produce_pos)
    {
        return (produce_pos != 0) and (produce_pos != ARMED);
    }

  public:
    using base::base;
    /// @brief  Discard the received data. A side armed for receiving stays armed,
    ///         as its transfer is still in flight. The caller must exclude the reader.
    void discard();
    /// @brief  Copy received data out of the buffer (consumer side).
    /// @return the number of bytes copied
    size_type read(uint8_t* data, size_type length);
    /// @brief  Claim a free side to receive into.
    /// @return the claimed side, or an empty span if neither side is free
    std::span<uint8_t> empty_side()
    {
        // the side is claimed, so the reader's and the receiver's threads can't arm the same side,
        // even when a completed side's data isn't published yet
        for (size_type i = 0; i < 2; ++i)
        {
            if (size_type free = 0; produce_pos_[i].compare_exchange_strong(free, ARMED))
            {
                return {buffer_of(i), size()};
            }
        }
        return {};
    }
    /// @brief  Release a side claimed by empty_side(), when its transfer couldn't be started.
    void release(const std::span<uint8_t>& side)
    {
        size_type armed = ARMED;
        produce_pos_[side_of(side)].compare_exchange_strong(armed, 0);
    }
    /// @brief  Release the armed sides, when their transfers ended without completion
    ///         (the endpoint was closed). The received data is kept.
    void release_armed()
    {
        for (auto& pos : produce_pos_)
        {
            size_type armed = ARMED;
            pos.compare_exchange_strong(armed, 0);
        }
    }
    /// @brief  Publish the data received into an armed side (producer side, on completion).
    /// @return true if the other side is free, so it can be armed
    bool set_produced(const std::span<uint8_t>& data)
    {
        const size_type produce_idx = side_of(data);
        assert(produce_pos_[produce_idx].load() == ARMED);
        // an empty side 0 ends at 0, which frees it
        produce_pos_[produce_idx].store(static_cast<size_type>(data.data() - buffer()) +
                                        data.size());
        return produce_pos_[size_type{1} - produce_idx].load() == 0;
    }
};

/// @brief  Double buffer for a byte stream sent over an IN endpoint, by one producer
///         and the endpoint's completion (the consumer), which may run in different threads.
///         The side in front holds the older data, and it's the one in flight, if any.
///         Writes append to the front side until it's started, and to the back side after that.
///         The whole state is a single atomic word, so starting a transfer is decided
///         by a single compare-and-swap, and at most one transfer is in flight.
class serial_tx_buffer : public double_buffer<uint8_t>
{
    using base = double_buffer<uint8_t>;
    using base::buffer;
    using base::buffer_of;
    using base::size;
    using base::size_type;

    static constexpr unsigned LENGTH_BITS = 15;

    struct state
    {
        // no default member initializers, std::atomic value-initializes the state to zero
        uint32_t front_length : LENGTH_BITS;
        uint32_t back_length : LENGTH_BITS;
        uint32_t front : 1;
        uint32_t consuming : 1;

        /// @brief  Drop the front side, its data is sent, and bring the back side forward.
        void pop_front()
        {
            front_length = back_length;
            back_length = 0;
            front = front ^ 1U;
        }
    };
    static_assert(sizeof(state) == sizeof(uint32_t));

    std::atomic<state> state_;

    /// @brief  Atomically update the state.
    /// @param  update: modifies its state argument, returns false to leave the state as it is
    /// @return the state before and after the update
    template <typename TUpdate>
    std::pair<state, state> modify(TUpdate update)
    {
        state prev = state_.load();
        while (true)
        {
            state next = prev;
            if (not update(next))
            {
                return {prev, prev};
            }
            // on failure, prev is reloaded and the update is retried on it
            if (state_.compare_exchange_weak(prev, next))
            {
                return {prev, next};
            }
        }
    }
    /// @brief  End the consumption of the front side, without starting the next one.
    void stop_consume(bool sent);
    std::span<const uint8_t> front_data(const state& s)
    {
        return {buffer_of(s.front), s.front_length};
    }

  public:
    /// @brief  The largest supported side size, half of the buffer.
    static constexpr size_t MAX_SIDE_SIZE = (size_t{1} << LENGTH_BITS) - 1;

    explicit serial_tx_buffer(const std::span<uint8_t>& space)
        : base(space)
    {
        assert(size() <= MAX_SIDE_SIZE);
    }
    /// @brief  Discard the data that isn't being sent. A transfer in flight completes as usual,
    ///         as the endpoint still owns its data.
    void discard()
    {
        modify(
            [](state& st)
            {
                st.back_length = 0;
                if (st.consuming == 0)
                {
                    st.front_length = 0;
                }
                return true;
            });
    }
    /// @brief  Undo the consumption of a span returned by write() or advance(),
    ///         when it couldn't be sent.
    void cancel_consume(const std::span<const uint8_t>& data)
    {
        // a ZLP: the data itself is already sent
        stop_consume(data.empty());
    }
    /// @brief  Drop the side being consumed, when its transfer ended without completion
    ///         (the endpoint was closed). The other side's data is sent by the next write().
    void abort_consume() { stop_consume(true); }
    /// @brief  Copy data into the buffer (producer side).
    /// @param  length: in: the size of data, out: the number of bytes copied
    /// @return the span to send, when the caller has to start the transfer
    std::optional<std::span<const uint8_t>> write(const uint8_t* data, size_t* length);
    /// @brief  Release the sent span (consumer side, on transfer completion).
    /// @return the next span to send (empty for a ZLP), if any
    std::optional<std::span<const uint8_t>> advance(const std::span<const uint8_t>& data,
                                                    bool needs_zlp);
};

} // namespace usb
