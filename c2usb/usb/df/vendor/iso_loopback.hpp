// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include "c2usb.hpp"
#include "usb/df/config.hpp"
#include "usb/df/function.hpp"
#include "usb/df/message.hpp"
#include "usb/df/stream/iso_in.hpp"
#include "usb/df/stream/iso_out.hpp"
#include "usb/standard/descriptors.hpp"

namespace usb::df::loopback
{
/// @brief  A queue of packets, only used in the USB dispatch context.
class packet_queue
{
  public:
    using size_type = uint16_t;

    /// @param  sizes: a size for each packet slot, one more than the packets it can hold
    /// @param  data: the packet slots' memory, divided equally
    constexpr packet_queue(const std::span<size_type>& sizes, const std::span<uint8_t>& data)
        : sizes_(sizes), data_(data)
    {}

    /// @return false if the queue is full, or the packet is larger than a slot
    bool push(const std::span<const uint8_t>& packet);
    /// @brief  Takes the oldest packet. The part that doesn't fit is lost.
    /// @return the size of the packet copied to @p space, 0 if the queue is empty
    size_type pop(const std::span<uint8_t>& space);
    void clear() { read_ = write_; }

  private:
    [[nodiscard]] size_t next(size_t slot) const
    {
        return ((slot + 1) == sizes_.size()) ? 0 : slot + 1;
    }
    [[nodiscard]] std::span<uint8_t> slot(size_t index) const
    {
        const size_t size = data_.size() / sizes_.size();
        return data_.subspan(index * size, size);
    }

    const std::span<size_type> sizes_;
    const std::span<uint8_t> data_;
    size_t write_{}; // the next slot to write
    size_t read_{};  // the oldest packet, the queue is empty if equal to write_
};

/// @brief  A vendor specific function to test isochronous streams with: the packets of an OUT
///         endpoint are sent back on an IN endpoint, in order. The interface has no endpoint in
///         alternate setting 0, and its endpoints have a different packet size in each other one.
///         While there's no packet to send back, ZLPs are sent; received ZLPs aren't sent back.
///
///         Use it through @ref iso_function, which has the memory.
class iso_function_base : public named_function
{
  public:
    /// @brief  The alternate settings, besides 0: a quarter, a half, and all of the element's
    ///         packet size (the parts rounded down to a multiple of 4). Only the last one has the
    ///         element's additional transactions.
    static constexpr uint8_t ALT_SETTINGS = 3;

    /// @brief  The configuration entry. The function gets the SOFs, to
    ///         resume its streams after a failure.
    /// @param  packet_size: of the last alternate setting
    [[nodiscard]] config::elements<3> config_entry(endpoint::address out_ep_addr,
                                                   endpoint::address in_ep_addr,
                                                   uint16_t packet_size, uint8_t interval = 1,
                                                   uint8_t additional_transactions = 0);

    /// @return the `wMaxPacketSize` of an alternate setting
    [[nodiscard]] static uint16_t max_packet_size(const config::endpoint& ep, uint8_t alt_setting);

    [[nodiscard]] const stream::iso& out() const { return out_; }
    [[nodiscard]] const stream::iso& in() const { return in_; }
    /// @return the number of received packets that weren't sent back, as the queue was full
    [[nodiscard]] uint32_t dropped() const { return out_.dropped(); }

  protected:
    iso_function_base(const char_t* name, const std::span<uint8_t>& out_memory,
                      const std::span<uint8_t>& in_memory,
                      const std::span<packet_queue::size_type>& queue_sizes,
                      const std::span<uint8_t>& queue_data);

  private:
    class out_stream final : public stream::iso_out
    {
      public:
        out_stream(const std::span<uint8_t>& memory, packet_queue& queue)
            : iso_out(memory), queue_(queue)
        {}
        [[nodiscard]] uint32_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

      private:
        void consume(const std::span<const uint8_t>& data) override;
        [[nodiscard]] uint16_t max_packet_size(const config::endpoint& ep,
                                               uint8_t alt_setting) const override
        {
            return iso_function_base::max_packet_size(ep, alt_setting);
        }

        packet_queue& queue_;
        std::atomic<uint32_t> dropped_;
    };
    class in_stream final : public stream::iso_in
    {
      public:
        in_stream(const std::span<uint8_t>& memory, packet_queue& queue)
            : iso_in(memory), queue_(queue)
        {}

      private:
        size_type fill(const std::span<uint8_t>& space) override { return queue_.pop(space); }
        [[nodiscard]] uint16_t max_packet_size(const config::endpoint& ep,
                                               uint8_t alt_setting) const override
        {
            return iso_function_base::max_packet_size(ep, alt_setting);
        }

        packet_queue& queue_;
    };

    void describe_config(const config::interface& iface, uint8_t if_index,
                         df::buffer& buffer) const override;
    void enable(const config::interface& iface, uint8_t alt_sel) override;
    void disable(const config::interface& iface) override;
    void sof_callback(const config::interface& iface, uint32_t ticks) override;
    [[nodiscard]] uint8_t get_alt_setting(const config::interface& iface) const override;

    packet_queue queue_;
    out_stream out_;
    in_stream in_;
    std::array<ep_handle, 2> ephs_{};
    uint8_t alt_setting_{};
};

namespace detail
{
template <size_t MAX_PAYLOAD, size_t QUEUE_PACKETS>
struct iso_function_memory
{
    C2USB_USB_TRANSFER_ALIGN(uint8_t, out_memory)[stream::iso::memory_size(MAX_PAYLOAD)] {};
    C2USB_USB_TRANSFER_ALIGN(uint8_t, in_memory)[stream::iso::memory_size(MAX_PAYLOAD)] {};
    std::array<packet_queue::size_type, QUEUE_PACKETS + 1> queue_sizes{};
    std::array<uint8_t, (QUEUE_PACKETS + 1) * MAX_PAYLOAD> queue_data{};
};
} // namespace detail

/// @tparam MAX_PAYLOAD: the largest payload in a service interval at any speed: the packet size,
///         times the number of transactions
/// @tparam QUEUE_PACKETS: the number of packets that can wait to be sent back
template <size_t MAX_PAYLOAD, size_t QUEUE_PACKETS = 4>
class iso_function final : private detail::iso_function_memory<MAX_PAYLOAD, QUEUE_PACKETS>,
                           public iso_function_base
{
    using memory = detail::iso_function_memory<MAX_PAYLOAD, QUEUE_PACKETS>;

  public:
    explicit iso_function(const char_t* name = {})
        : iso_function_base(name, memory::out_memory, memory::in_memory, memory::queue_sizes,
                            memory::queue_data)
    {}
};

} // namespace usb::df::loopback
