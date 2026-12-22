// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include "usb/base.hpp"
#include "usb/df/stream/bulk.hpp"
#include "usb/df/transfer.hpp"

namespace usb::df::stream
{
/// @brief  An IN (device to host) bulk stream. The producer appends to one slot until that is full,
///         or the endpoint is idle, then the slot is sealed and sent.
///
///         The derived class is the formatter that lays out the slots: @ref byte_in for a byte
///         stream, NCM for an NTB per slot.
///         A cancelled transfer drops its slot. A failed submit and a stalled transfer keep it,
///         for the next commit or @ref resume().
class bulk_in : public bulk
{
  public:
    /// @brief  Gets space to write into. On success, @ref end_write() must follow.
    /// @param  size: the size to write, a byte stream may offer less
    /// @return ok; not_connected if not running; resource_unavailable_try_again if all slots are
    ///         taken (see @ref on_space()); message_size if it doesn't fit even an empty slot
    result begin_write(size_t size, std::span<uint8_t>& space);
    /// @brief  Ends the write, then sends if the endpoint is idle.
    /// @param  written: the written part of the space, from its start
    /// @param  commit: false to drop the written data
    /// @param  hold: true to wait for more data: it's sent once the slot is full, or by the next
    ///         write that isn't held, or by @ref flush()
    /// @return connection_reset if the stream was stopped or discarded meanwhile: the data is
    ///         dropped
    result end_write(const std::span<uint8_t>& written, bool commit = true, bool hold = false);
    /// @brief  Copies bytes into the stream, at most to the end of a slot.
    /// @return the number of bytes taken: 0 if the stream isn't running or it's full
    size_t write(const std::span<const uint8_t>& data);
    /// @brief  Drops the data that isn't in flight, from any thread. A write in progress is stale.
    void discard() { drop(true); }

    void resume() override;
    /// @brief  Sends the data that is held by @ref end_write(), from any thread.
    void flush();

  protected:
    /// @param  framed: true if each transfer must reach the host on its own, so a ZLP is sent even
    ///         if more data is queued; false for a byte stream
    bulk_in(const std::span<uint8_t>& buffer, slot_index slot_count, bool framed = false)
        : bulk(buffer, slot_count)
    {
        framed_ = framed;
    }

    /// @brief  Starts a new slot (producer).
    virtual void format_init(slot_index slot, const std::span<uint8_t>& space) = 0;
    /// @brief  Allocates in the slot (producer).
    /// @return the space to write, at most @p size; empty if nothing fits
    virtual std::span<uint8_t> format_allocate(slot_index slot, const std::span<uint8_t>& space,
                                               size_t size) = 0;
    /// @brief  Commits the data written into the allocated space (producer).
    virtual void format_commit(slot_index slot, const std::span<uint8_t>& space,
                               const std::span<uint8_t>& written) = 0;
    /// @brief  Ends the slot, once, in the context of the submit.
    /// @return the size of the transfer, not 0
    virtual size_type format_seal(slot_index slot, const std::span<uint8_t>& space) = 0;

    /// @brief  Owner hook: a slot was freed, in the completion context.
    virtual void on_space() {}
    /// @brief  Owner hook: only transfers shorter than this need a ZLP.
    [[nodiscard]] virtual size_t zlp_limit() const { return std::numeric_limits<size_t>::max(); }

    /// @brief  Tells that nothing more fits the slot, so it's sealed right after the commit.
    [[nodiscard]] virtual bool format_full([[maybe_unused]] slot_index slot,
                                           [[maybe_unused]] const std::span<uint8_t>& space) const
    {
        return false;
    }

  private:
    struct claim
    {
        slot_index slot{NO_SLOT}; // NO_SLOT for a ZLP
        bool seal{};              // the slot isn't sealed yet
    };
    bool claim_next(state& st, claim& next) const;
    void submit_claimed(ep_handle eph, const claim& next, uint32_t session, bool completing);
    void complete(const transfer& xfer) override;
    void seal_full_slot(slot_index slot);
};

} // namespace usb::df::stream
