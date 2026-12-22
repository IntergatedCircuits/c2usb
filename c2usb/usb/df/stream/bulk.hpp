// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/stream/base.hpp"
#include "usb/df/transfer.hpp"
#include <type_traits>

namespace usb::df::stream
{
/// @brief  The common base of @ref bulk_in and @ref bulk_out: a ring of equal slots, with the whole
///         state in one atomic word, so every transition is a single compare-and-swap.
///
///         One producer (IN) or consumer (OUT) may use the stream, from any thread. Completions,
///         @ref start() and @ref stop() run in the USB dispatch context.
///         One transfer is in flight at most: whoever takes the token in the word submits.
///         A transfer that isn't reported by the endpoint's close keeps the token and its buffer
///         until it's reported, or until the next configuration. See docs/bulk-stream.md.
class bulk : public base
{
  public:
    using slot_index = uint8_t;
    using size_type = transfer::size_type;
    static constexpr slot_index MAX_SLOTS = 4;
    /// @brief  Debug builds assert when a transfer is still unreported after this many closes.
    ///         Fewer may be legitimate, as Zephyr's MCUX UDC drivers report cancellations late.
    static constexpr uint8_t LOST_REPORT_CLOSES = 3;

    [[nodiscard]] slot_index slot_count() const { return slot_count_; }
    [[nodiscard]] size_type slot_size() const { return slot_size_; }
    /// @return true between @ref start() and @ref stop() (or the endpoint's close)
    [[nodiscard]] bool running() const { return load().has(RUNNING); }
    [[nodiscard]] bool in_flight() const override { return load().has(TOKEN); }

    /// @brief  Starts the stream, once its endpoint is open. OUT starts receiving.
    void start();
    /// @brief  Stops the stream: drops the data that isn't sent or read, and cancels the transfer.
    ///         A transfer that is being submitted meanwhile isn't cancelled, and may still be sent.
    void stop();
    /// @brief  Submits the next transfer, if there is one and the endpoint is idle. The streams
    ///         don't retry by themselves, the owner calls this after a failure.
    virtual void resume() = 0;
    /// @brief  Zeroes the slots, once the stream isn't used anymore.
    void scrub();

  protected:
    // slot states
    static constexpr uint8_t FREE = 0;
    static constexpr uint8_t BUSY = 1;  // in flight
    static constexpr uint8_t READY = 2; // IN: sealed, OUT: received
    static constexpr uint8_t APP = 3;   // IN: being assembled, OUT: being read
    static constexpr slot_index NO_SLOT = MAX_SLOTS;

    // The state's flags. Masks are used instead of bit-fields, as the compiler takes those apart
    // and reassembles them in every update.
    static constexpr uint32_t TOKEN = 1U
                                      << 10U; // a transfer is in flight, or about to be submitted
    static constexpr uint32_t STALE = 1U << 11U; // stopped or discarded since the token was taken
    static constexpr uint32_t RUNNING = 1U << 12U;
    static constexpr uint32_t APP_ACCESS = 1U << 13U; // the application accesses the APP slot,
                                                      // cleared by a stop
    static constexpr uint32_t STARTED = 1U << 14U;    // IN: the APP slot is initialized
    static constexpr uint32_t DIRTY = 1U << 15U;      // IN: the APP slot holds data
    static constexpr uint32_t ZLP = 1U << 16U;        // IN: a ZLP is pending
    static constexpr uint32_t HELD = 1U << 17U;       // IN: the APP slot waits for more data
    // the rest is the session, advanced when the configuration changes
    static constexpr uint32_t SESSION = 1U << 18U;

    struct state
    {
        uint32_t word{}; // bits 0-7: the slot states, bits 8-9: the oldest slot, then the flags

        [[nodiscard]] bool has(uint32_t flag) const { return (word & flag) != 0; }
        void set(uint32_t flags) { word |= flags; }
        void clear(uint32_t flags) { word &= ~flags; }
        [[nodiscard]] uint32_t session() const { return word / SESSION; }

        [[nodiscard]] slot_index head() const { return static_cast<slot_index>((word >> 8U) & 3U); }
        void set_head(slot_index i) { word = (word & ~(3U << 8U)) | (uint32_t{i} << 8U); }
        [[nodiscard]] uint8_t slot(slot_index i) const
        {
            return static_cast<uint8_t>((word >> (2U * i)) & 3U);
        }
        void set_slot(slot_index i, uint8_t value)
        {
            word = (word & ~(3U << (2U * i))) | (uint32_t{value} << (2U * i));
        }
        /// @return the low bit of the BUSY (0b01) slot's field, if there is one
        [[nodiscard]] uint32_t busy_bit() const { return word & ~(word >> 1U) & 0x55U; }
        void take_token()
        {
            set(TOKEN);
            clear(STALE);
        }
    };
    static_assert(sizeof(state) == sizeof(uint32_t));
    static_assert(MAX_SLOTS <= 4, "the head is 2 bits");

    /// @param  buffer: the slots' memory. Its start, and the size of each slot
    ///         (`buffer.size() / slot_count` bytes) must be multiples of
    ///         @ref c2usb::USB_TRANSFER_ALIGNMENT, so with a data cache no slot shares a cache line
    ///         with another one, or with anything else
    /// @param  slot_count: the number of slots, 1 to @ref MAX_SLOTS
    bulk(const std::span<uint8_t>& buffer, slot_index slot_count);

    [[nodiscard]] state load() const { return std::bit_cast<state>(word_.load()); }
    /// @brief  Atomically updates the state.
    /// @param  update: modifies its state argument (may be retried). If it returns a bool, false
    ///         leaves the state as it is
    /// @return the state before the update; as an optional if @p update returns a bool, empty if
    ///         the state was left
    template <typename TUpdate>
    auto modify(TUpdate update)
    {
        constexpr bool conditional = std::is_same_v<bool, std::invoke_result_t<TUpdate, state&>>;
        using return_type = std::conditional_t<conditional, std::optional<state>, state>;
        uint32_t prev = word_.load();
        while (true)
        {
            auto next = std::bit_cast<state>(prev);
            if constexpr (conditional)
            {
                if (not update(next))
                {
                    return return_type{};
                }
            }
            else
            {
                update(next);
            }
            if (word_.compare_exchange_weak(prev, std::bit_cast<uint32_t>(next)))
            {
                return return_type{std::bit_cast<state>(prev)};
            }
        }
    }

    /// @return the start of the slot, or the end of the buffer for @ref NO_SLOT (a ZLP)
    [[nodiscard]] uint8_t* slot_data(slot_index i) const
    {
        return buffer_ + (size_t{slot_size_} * ((i == NO_SLOT) ? slot_count_ : i));
    }
    [[nodiscard]] std::span<uint8_t> slot_space(slot_index i) const
    {
        return {slot_data(i), slot_size_};
    }
    [[nodiscard]] slot_index next(slot_index i) const
    {
        return ((i + 1) == slot_count_) ? slot_index{0} : static_cast<slot_index>(i + 1);
    }
    /// @return the oldest slot in the state @p value, or @ref NO_SLOT
    [[nodiscard]] slot_index find(state st, uint8_t value) const
    {
        // the low bit of each slot's field is set where the state matches
        const uint32_t differs = st.word ^ (value * 0x55U);
        const uint32_t matches = ~(differs | (differs >> 1U)) & 0x55U & ring_mask_;
        if (matches == 0)
        {
            return NO_SLOT;
        }
        // those from the head on come before the wrapped around ones
        const uint32_t from_head = matches & (0xFFU << (2U * st.head()));
        return static_cast<slot_index>(
            static_cast<unsigned>(std::countr_zero((from_head != 0) ? from_head : matches)) / 2U);
    }

    /// @brief  Drops the data that isn't in flight, and revokes the application's slot.
    /// @return the state before
    state drop(bool keep_running);
    /// @brief  Submits the transfer that the token was taken for.
    /// @param  eph: the endpoint, loaded before the token was taken
    /// @param  session: of the state that the token was taken in
    /// @param  keep: whether the slot stays READY if this fails, otherwise it's freed
    /// @param  completing: called from @ref complete()
    void submit_slot(ep_handle eph, slot_index slot, size_type size, uint32_t session, bool keep,
                     bool completing);
    /// @return the slot of the completed transfer (@ref NO_SLOT for a ZLP), nothing if it isn't
    ///         the one in flight
    [[nodiscard]] std::optional<slot_index> completed_slot(const transfer& xfer) const
    {
        const auto st = load();
        const uint32_t busy = st.busy_bit();
        const auto slot = static_cast<slot_index>(
            (busy == 0) ? NO_SLOT : (static_cast<unsigned>(std::countr_zero(busy)) / 2U));
        if (not st.has(TOKEN) or (xfer.const_data() != slot_data(slot)))
        {
            return std::nullopt;
        }
        return slot;
    }
    /// @brief  Releases the token, and the slot in flight.
    /// @param  ready: the slot becomes READY instead of FREE, unless the transfer is stale
    void end_transfer(state& st, bool ready) const
    {
        const bool keep = ready and not st.has(STALE);
        const uint32_t busy = st.busy_bit();
        if (busy == 0)
        {
            st.word |= keep ? ZLP : 0U;
        }
        else if (keep)
        {
            st.word += busy * (READY - BUSY);
        }
        else
        {
            st.clear(busy);
            if (const auto head = st.head(); busy == (1U << (2U * head)))
            {
                st.set_head(next(head));
            }
        }
        st.clear(TOKEN);
    }
    /// @brief  Ends the completed transfer with @ref end_transfer(), then submits the next one, or
    ///         calls @ref on_retry_needed() if this failed, but not by a stop.
    /// @param  claim: takes the token for the next transfer in its state argument, if there's one
    /// @param  submit: submits what was claimed, to the endpoint and in the session of its
    /// arguments
    /// @return the state before, without the token if the transfer was reclaimed already
    template <typename TClaim, typename TSubmit>
    state finish(const transfer& xfer, bool ready, TClaim claim, TSubmit submit)
    {
#ifndef NDEBUG
        dbg_unreported_.store(0);
#endif
        const auto eph = eph_.load();
        bool claimed = false;
        const auto prev = modify(
            [&](state& st)
            {
                if (not st.has(TOKEN))
                {
                    return false;
                }
                // a stale transfer may have held up a restarted stream
                const bool proceed = xfer.success() or st.has(STALE);
                end_transfer(st, ready);
                claimed = proceed and claim(st);
                return true;
            });
        if (not prev)
        {
            return {};
        }
        if (claimed)
        {
            submit(eph, prev->session());
        }
        // after a failure the owner resumes
        else if (not xfer.success() and not prev->has(STALE) and running())
        {
            on_retry_needed();
        }
        return *prev;
    }

    /// @brief  Owner hook: a submit or a transfer failed while running, and nothing else will
    ///         retry it. The owner should call @ref resume() a little later, **not from here**,
    ///         as a persistent failure would recurse. It's called in the context of the failure
    ///         (which may be an ISR), so it must not block.
    virtual void on_retry_needed() {}

    void attach(mac& m, ep_handle eph, const config::endpoint& ep, uint8_t alt_setting) override;
    void detach() override;

    // NOLINTBEGIN(*-non-private-member-variables-in-classes)
    std::atomic<ep_handle> eph_;
    bool framed_{}; // IN: see bulk_in(), here it takes no memory
    uint16_t packet_size_{};
    std::array<size_type, MAX_SLOTS> length_{}; // the data size, owned with the slot
    // NOLINTEND(*-non-private-member-variables-in-classes)

  private:
    const slot_index slot_count_;
    const uint8_t ring_mask_; // the bits of the used slots
    const size_type slot_size_;
    uint8_t* const buffer_;
    std::atomic<uint32_t> word_;
    std::atomic<mac*> mac_;
#ifndef NDEBUG
    // 0: the port hasn't accepted the transfer, otherwise 1 + the closes since that
    std::atomic<uint8_t> dbg_unreported_;
#endif
};

} // namespace usb::df::stream
