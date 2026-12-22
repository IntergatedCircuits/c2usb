// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include "usb/df/stream/bulk_in.hpp"

namespace usb::df::stream
{
/// @brief  A coalescing byte stream (CDC-ACM).
///
///         bulk_in.cpp must not include this: the compiler would devirtualize to it, which links it
///         into images that only use another formatter.
class byte_in : public bulk_in
{
  protected:
    using bulk_in::bulk_in;

  private:
    void format_init(slot_index slot, [[maybe_unused]] const std::span<uint8_t>& space) override
    {
        length_[slot] = 0;
    }
    std::span<uint8_t> format_allocate(slot_index slot, const std::span<uint8_t>& space,
                                       size_t size) override
    {
        const auto rest = space.subspan(length_[slot]);
        return rest.first(std::min(rest.size(), size));
    }
    void format_commit(slot_index slot, [[maybe_unused]] const std::span<uint8_t>& space,
                       const std::span<uint8_t>& written) override
    {
        assert(written.data() == (space.data() + length_[slot]));
        length_[slot] = static_cast<size_type>(length_[slot] + written.size());
    }
    [[nodiscard]] bool format_full(slot_index slot, const std::span<uint8_t>& space) const override
    {
        return length_[slot] == space.size();
    }
    size_type format_seal(slot_index slot,
                          [[maybe_unused]] const std::span<uint8_t>& space) override
    {
        return length_[slot];
    }
};

} // namespace usb::df::stream
