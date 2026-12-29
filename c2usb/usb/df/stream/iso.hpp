// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include "c2usb.hpp"
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/stream/base.hpp"
#include "usb/df/transfer.hpp"

namespace usb::df::stream
{
/// @brief  The common base of @ref iso_in and @ref iso_out: keeps an isochronous endpoint supplied
///         with transfers for as long as it's open, one per service interval. At each completion
///         the spare buffer is submitted first, then the owner is called on the completed one,
///         which becomes the new spare.
///
///         Everything runs in the USB dispatch context, except @ref underruns() and
///         @ref in_flight(). The port mustn't report a completion from within a submit, and the
///         owner mustn't reopen the endpoint from its callback.
///
///         A transfer that isn't reported by the endpoint's close keeps its buffer until it's
///         reported, or until the next configuration. Meanwhile the reopened stream runs on the
///         buffer that is left, if any, without a spare. See docs/iso-stream.md.
class iso : public base
{
  public:
    using size_type = transfer::size_type;
    /// @brief  One in flight, and the spare.
    static constexpr uint8_t BUFFERS = 2;

    /// @brief  Counts how often the open endpoint was left without a transfer, for any reason: a
    ///         failed submit or transfer, or no spare. Wraps around. From any context.
    [[nodiscard]] uint32_t underruns() const { return underruns_.load(std::memory_order_relaxed); }

    /// @return true if the open endpoint has a transfer, from any context
    [[nodiscard]] bool in_flight() const override { return in_flight_.load(); }

    /// @brief  Submits the next transfer, if the endpoint is open and has none: restarts the stream
    ///         after a failure. An owner that calls @ref function::forward_sof() has each SOF do it.
    ///         Only in the USB dispatch context.
    void resume();

    /// @return the size of the stream's memory for transfers of up to @p max_payload bytes
    [[nodiscard]] static constexpr size_t memory_size(size_t max_payload)
    {
        return size_t{BUFFERS} *
               c2usb::aligned_size<c2usb::detail::usb_transfer_aligned>(max_payload);
    }

  protected:
    /// @param  memory: @ref memory_size() bytes for the largest alternate setting's payload in a
    ///         service interval, aligned with @ref C2USB_USB_TRANSFER_ALIGN()
    explicit iso(const std::span<uint8_t>& memory);

  private:
    struct buffer
    {
        uint8_t* data;
        size_type size; // of its next transfer
    };

    /// @brief  Calls the owner on a buffer, to prepare it for its next transfer.
    /// @param  space: the buffer, as large as the payload limit of the alternate setting
    /// @param  completed: the buffer's successful transfer, nullptr if there's none to handle
    /// @return the size of the next transfer
    virtual size_type serve(const std::span<uint8_t>& space, const transfer* completed) = 0;

    void attach(mac& m, ep_handle eph, const config::endpoint& ep, uint8_t alt_setting) override;
    void detach() override;
    void complete(const transfer& xfer) override;
    void sof_callback([[maybe_unused]] uint32_t ticks) override { resume(); }

    void push(uint8_t* data, const transfer* completed);
    void pop();
    void check_underrun();

    // The first one is in flight if in_flight_ is set, the others wait for their submit. A missing
    // one is in the owner's callback, or lost: submitted before a close, and not reported yet.
    std::array<buffer, BUFFERS> queue_{};
    uint8_t* const memory_;
    mac* mac_{}; // only while attached
    const size_type buffer_size_;
    size_type limit_{}; // the payload in a service interval, in this alternate setting
    ep_handle eph_;     // kept when closed, a different one tells a new configuration
    uint8_t queued_{};

    // only written in the dispatch context, so loads and stores are enough (Cortex-M0+ has no
    // atomic read-modify-write)
    std::atomic<bool> in_flight_;
    std::atomic<uint32_t> underruns_;
};

} // namespace usb::df::stream
