// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/stream/bulk.hpp"
#include "usb/df/transfer.hpp"

namespace usb::df::stream
{
/// @brief  An OUT (host to device) bulk stream: receives into its free slots, one at a time, and
///         hands them to the consumer in order. Each slot must be a multiple of the packet size.
///
///         A failed transfer frees its slot, and reception stops until @ref resume().
class bulk_out : public bulk
{
  public:
    /// @brief  Takes the oldest received slot (consumer). Returns the same slot until it's
    ///         consumed or released, or the stream is stopped, which revokes it: its memory stays
    ///         untouched until the next call.
    /// @return the slot's unconsumed data, empty if nothing is received
    std::span<const uint8_t> front();
    /// @return the slot that @ref front() returned
    [[nodiscard]] slot_index front_slot() const { return load().head(); }
    /// @brief  Tells whether @ref front() took a slot since the last call of this. After a reset
    /// that
    ///         may be the same slot again, with new data.
    [[nodiscard]] bool newly_taken() { return std::exchange(newly_taken_, false); }
    /// @brief  Consumes data of the front slot, and releases it once it's all consumed.
    void consume(size_t size);
    /// @brief  Releases the front slot, with the data that is left in it.
    void release();
    /// @brief  Copies received bytes, at most to the end of the front slot.
    /// @return the number of bytes copied
    size_t read(const std::span<uint8_t>& data);
    /// @brief  Drops the received data (consumer). The transfer in flight stays.
    void discard();

    void resume() override;

  protected:
    using bulk::bulk;

    /// @brief  Owner hook: processes the received data in place before it's published, in the
    ///         completion context.
    /// @return the size of the data to publish, from its start: 0 to free the slot
    virtual size_type on_received([[maybe_unused]] slot_index slot, const std::span<uint8_t>& data)
    {
        return static_cast<size_type>(data.size());
    }
    /// @brief  Owner hook: a slot was published, in the completion context.
    virtual void on_data() {}

  private:
    void attach(mac& m, ep_handle eph, const config::endpoint& ep, uint8_t alt_setting) override;
    bool claim_next(state& st, slot_index& slot) const;
    void complete(const transfer& xfer) override;

    // only accessed by the consumer
    size_type read_pos_{}; // in the front slot
    bool newly_taken_{};
};

} // namespace usb::df::stream
