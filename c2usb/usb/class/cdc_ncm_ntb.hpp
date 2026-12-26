// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include "c2usb.hpp"
#include "usb/class/cdc.hpp"
#include <type_traits>

namespace usb::cdc::ncm
{
// These definitions aren't meant to represent the standard definitions, but rather
// to provide a portable (device/host role independent) way to manage NTBs.

/// @brief  Verify the validity of an NTB, checking basic format requirements,
///         and ensuring that all datagram pointers and lengths are within the bounds of the NTB
/// @tparam BIT_SIZE: the bit size of the NTB format (16 or 32)
/// @param  ntb: the NTB data to validate
/// @return true if the NTB is valid, false otherwise
template <size_t BIT_SIZE>
bool is_valid_ntb(std::span<const uint8_t> ntb)
{
    if (ntb.size() < ntb::min_size<BIT_SIZE>())
    {
        return false;
    }
    // verify the header first
    // (the block length needn't be aligned: e.g. Linux ends the NTB with the last datagram)
    auto* hdr = std_layout_cast<const ntb::header<BIT_SIZE>*>(ntb.data());
    if (not hdr->is_signature_valid() or (hdr->BlockLength > ntb.size()) or
        (hdr->HeaderLength != sizeof(*hdr)))
    {
        return false;
    }

    // very rough estimate, but sufficient to avoid excessive loops on malformed NTBs
    const size_t max_dg_count = ntb.size() / usb::cdc::ncm::DATAGRAM_MIN_LENGTH;

    size_t dg_count = 0;
    // NTB32 indices are 32 bit wide, so bounds are checked by subtraction to avoid wrap-around
    uint32_t ndp_idx = hdr->NdpIndex;
    auto* dpt = std_layout_cast<const ntb::datagram_pointer_table<BIT_SIZE>*>(ntb.data() + ndp_idx);

    // verify all tables
    while ((ndp_idx >= sizeof(*hdr)) and (ndp_idx < ntb.size()) and
           ((ntb.size() - ndp_idx) > sizeof(*dpt)) and dpt->is_signature_valid() and
           (dpt->Length >= (sizeof(*dpt) + sizeof(ntb::datagram_ptr<BIT_SIZE>))) and
           (dpt->Length <= (ntb.size() - ndp_idx)))
    {
        // verify all datagram pointers in the table
        size_t dg_idx = 0;
        for (; dg_idx < (dpt->Length - sizeof(*dpt)) / sizeof(ntb::datagram_ptr<BIT_SIZE>);
             ++dg_idx)
        {
            auto& dg = dpt->Datagram[dg_idx];
            dg_count++;
            // datagram bounds check
            if ((dg.DatagramIndex < sizeof(*hdr)) or (dg.DatagramIndex > ntb.size()) or
                (dg.DatagramLength > (ntb.size() - dg.DatagramIndex)) or
                (dg.DatagramLength < DATAGRAM_MIN_LENGTH))
            {
                return false;
            }
            // datagram count overflow (e.g. through loops) check
            if (dg_count > max_dg_count)
            {
                return false;
            }
        }
        // the last datagram pointer must be null
        if ((dpt->Datagram[dg_idx].DatagramIndex | dpt->Datagram[dg_idx].DatagramLength) != 0)
        {
            return false;
        }
        ndp_idx = dpt->NextNdpIndex;
        // indicates last NDP
        if (ndp_idx == 0)
        {
            return true;
        }

        dpt = std_layout_cast<const ntb::datagram_pointer_table<BIT_SIZE>*>(ntb.data() + ndp_idx);
    }
    return false;
}

/// @brief  The layout constraints of an NTB in a buffer of a given size
/// @tparam BIT_SIZE: the bit size of the NTB format (16 or 32)
template <size_t BIT_SIZE>
struct ntb_layout
{
    static_assert((BIT_SIZE == 16) or (BIT_SIZE == 32),
                  "Only 16 and 32 bit NTB formats are defined");
    using size_type = bitfilled::sized_unsigned_t<BIT_SIZE / 8>;

    /// @return the size of the largest datagram that fits in an NTB of @p size bytes,
    ///         negative if not even an empty NTB fits
    [[nodiscard]] static constexpr int max_datagram_size(size_t size)
    {
        return int(size) -
               int(sizeof(ntb::header<BIT_SIZE>) + sizeof(ntb::datagram_pointer_table<BIT_SIZE>) +
                   sizeof(ntb::datagram_ptr<BIT_SIZE>));
    }
    [[nodiscard]] static constexpr size_t max_datagram_count(size_t size)
    {
        return size / usb::cdc::ncm::DATAGRAM_MIN_LENGTH;
    }
    /// @return true if NTBs can be laid out in buffers of @p size bytes: the size must fit the
    ///         size fields of the NTB format (e.g. 65535 bytes for NTB16)
    [[nodiscard]] static constexpr bool buffer_size_valid(size_t size)
    {
        return (uint64_t(size) <= std::numeric_limits<size_type>::max()) and
               (max_datagram_size(size) >= int(DATAGRAM_MIN_LENGTH));
    }
};

/// @brief  The limits of the IN NTBs, as the host sets them with SET_NTB_INPUT_SIZE
/// @tparam BIT_SIZE: the bit size of the NTB format (16 or 32)
template <size_t BIT_SIZE>
struct ntb_input_limits
{
    using size_type = ntb_layout<BIT_SIZE>::size_type;

    size_type max_size{};      // dwNtbInMaxSize
    size_type max_datagrams{}; // wNtbInMaxDatagrams, 0 for no limit

    bool operator==(const ntb_input_limits&) const = default;

    /// @brief  Performs the SET_NTB_INPUT_SIZE request, validating and applying it
    /// @param  msg: the control message containing the new input size
    /// @param  buffer_size: the size of the buffers that the NTBs are assembled in
    /// @return True if the input size was successfully set, false otherwise
    bool set(const std::span<const uint8_t>& msg, size_t buffer_size)
    {
        ntb::input_size request{};

        // request size check
        if ((msg.size() != sizeof(request.dwNtbInMaxSize))
#if CONFIG_C2USB_NTB_IN_MAX_DG
            and (msg.size() != sizeof(request))
#endif
        )
        {
            return false;
        }
        std::memcpy(static_cast<void*>(&request), msg.data(), msg.size());

        // dwNtbInMaxSize must be within bounds
        const uint32_t size = request.dwNtbInMaxSize;
        if ((size <= (sizeof(ntb::header<BIT_SIZE>) +
                      sizeof(ntb::datagram_pointer_table<BIT_SIZE>) + DATAGRAM_MIN_LENGTH)) or
            (size > buffer_size))
        {
            return false;
        }
        max_size = static_cast<size_type>(size);
#if CONFIG_C2USB_NTB_IN_MAX_DG
        // if the request includes the wNtbInMaxDatagrams field, apply it
        if (msg.size() == sizeof(request))
        {
            max_datagrams = request.wNtbInMaxDatagrams;
        }
#endif
        return true;
    }
};

/// @brief  An NTB that is being assembled for transmission. The object lives in the buffer itself,
///         in the place of the NTB header, so it takes no other memory:
///         @ref create() it, then allocate and commit (or append) datagrams, then @ref seal() it
///         once, which replaces it with the header.
/// @tparam BIT_SIZE: the bit size of the NTB format (16 or 32)
template <size_t BIT_SIZE>
class tx_ntb
{
  public:
    using layout = ntb_layout<BIT_SIZE>;
    using size_type = layout::size_type;
    using limits = ntb_input_limits<BIT_SIZE>;

    /// @brief  Starts a new NTB in a buffer. Whatever the buffer holds is dropped.
    /// @param  buffer: the memory of the NTB, 32-bit aligned, which must stay valid until the NTB
    ///         is sent, and be of a valid size, see @ref ntb_layout::buffer_size_valid()
    /// @param  input_limits: the limits of this NTB, a later change of them doesn't affect it.
    ///         To apply new ones to an NTB that is still @ref empty(), create it again.
    /// @param  sequence: the sequence number of the NTB
    /// @return the NTB, at the start of the buffer
    static tx_ntb& create(const std::span<uint8_t>& buffer, const limits& input_limits,
                          uint16_t sequence)
    {
        assert(layout::buffer_size_valid(buffer.size()));
        // NOLINTNEXTLINE(*-type-reinterpret-cast)
        assert((reinterpret_cast<std::uintptr_t>(buffer.data()) % alignof(uint32_t)) == 0);
        return *::new (static_cast<void*>(buffer.data()))
            tx_ntb(end_of(buffer, input_limits), count_limit(input_limits), sequence);
    }

    /// @return the NTB that was created in the buffer, and isn't sealed yet
    [[nodiscard]] static tx_ntb& in(const std::span<uint8_t>& buffer)
    {
        // NOLINTNEXTLINE(bugprone-casting-through-void): the buffer is aligned, see create()
        return *std::launder(static_cast<tx_ntb*>(static_cast<void*>(buffer.data())));
    }

    tx_ntb(const tx_ntb&) = delete;
    tx_ntb& operator=(const tx_ntb&) = delete;
    tx_ntb(tx_ntb&&) = delete;
    tx_ntb& operator=(tx_ntb&&) = delete;
    ~tx_ntb() = default;

    [[nodiscard]] bool empty() const { return count() == 0; }
    [[nodiscard]] uint16_t sequence() const { return sequence_; }
    /// @return true if creating it again in @p buffer with these limits wouldn't change it
    [[nodiscard]] bool has_limits(const std::span<uint8_t>& buffer, const limits& value) const
    {
        return (end_ == end_of(buffer, value)) and (max_count_ == count_limit(value));
    }

    /// @return true if two datagrams of @p sz bytes fit
    [[nodiscard]] bool fits_two(size_t sz) const
    {
        return ((count() + 1U) < max_count_) and
               fits((size_t{2} * c2usb::aligned_size<uint32_t>(sz)) + sizeof(datagram_ptr));
    }

    /// @brief  Allocate space for a datagram to be filled in-place, and to be committed with
    ///         commit_datagram()
    /// @param  sz: datagram payload size in bytes
    /// @return writable span of the reserved area, or empty on failure
    [[nodiscard]] std::span<uint8_t> allocate_datagram(size_t sz)
    {
        if ((sz < DATAGRAM_MIN_LENGTH) or not fits(sz))
        {
            return {};
        }
        return {data() + tail(), sz};
    }

    /// @brief  Finalize a datagram allocated with allocate_datagram(), making it part of the NTB
    /// @param  dg: the datagram span returned by the last allocate_datagram() call
    void commit_datagram(const std::span<uint8_t>& dg)
    {
        assert((dg.size() >= DATAGRAM_MIN_LENGTH) and (dg.data() == (data() + tail())) and
               fits(dg.size()));

        count_ = static_cast<uint16_t>(count() + 1U);
        // the pointers are saved backwards from the end, as their final place isn't known yet
        auto* ptr = std_layout_cast<datagram_ptr*>(data() + pointers_offset());
        ptr->DatagramIndex = tail();
        ptr->DatagramLength = static_cast<size_type>(dg.size());
        tail_ = static_cast<size_type>(tail() + c2usb::aligned_size<uint32_t>(dg.size()));
    }

    /// @brief  Append a datagram to the NTB
    /// @tparam TIterator: an input iterator type with value type convertible to uint8_t
    /// @param  begin: the beginning of the datagram data
    /// @param  end: the end of the datagram data
    /// @return true if the datagram was successfully appended, false if it did not fit
    template <typename TIterator>
    bool append_datagram(TIterator begin, TIterator end)
        requires(std::is_convertible_v<
                 std::decay_t<typename std::iterator_traits<TIterator>::value_type>, uint8_t>)
    {
        const auto dg = allocate_datagram(static_cast<size_t>(std::distance(begin, end)));
        if (dg.empty())
        {
            return false;
        }
        std::copy(begin, end, dg.begin());
        commit_datagram(dg);
        return true;
    }

    /// @brief  Completes the NTB, which must hold datagrams. **This ends the object's lifetime**,
    ///         the NTB header takes its place: only @ref create() may use the buffer again.
    /// @return the NTB ready for transmission, from the start of the buffer
    std::span<const uint8_t> seal()
    {
        assert(not empty());
        // layout while populating:
        // +------------------------------------------------------------------------------------+
        // | tx_ntb | datagram 0 | ... | datagram N | empty         | reverse datagram pointers |
        // +------------------------------------------------------------------------------------+
        //
        // the below transformation results in:
        // +------------------------------------------------------------------------------------+
        // | header | datagram 0 | ... | datagram N | datagram pointer table | empty (not sent) |
        // +------------------------------------------------------------------------------------+
        // (note the overlap between reverse datagram pointers and datagram pointer table)

        // the fields are gone once the header is constructed
        uint8_t* const buffer = data();
        const size_t dg_count = count();
        const size_type table_offset = tail();
        const uint16_t sequence_number = sequence();
        auto* const saved = std_layout_cast<datagram_ptr*>(buffer + pointers_offset());

        // Order the pointers, then move them to their place in the table, which is right after the
        // last datagram. The two may overlap, at any offset. The rest of the table is written
        // after the move, as it may overlap the saved pointers as well.
        auto* dpt = std_layout_cast<pointer_table*>(buffer + table_offset);
        if (dg_count == 1)
        {
            // the common case, without the calls
            const datagram_ptr only = saved[0];
            dpt->Datagram[0] = only;
        }
        else
        {
            std::reverse(saved, saved + dg_count);
            std::memmove(static_cast<void*>(dpt->Datagram), saved, dg_count * sizeof(datagram_ptr));
        }
        // a null element ends the datagram pointer table
        dpt->Datagram[dg_count] = {};
        // no further tables, and the reserved fields are 0
        std::memset(static_cast<void*>(dpt), 0, sizeof(pointer_table) - sizeof(datagram_ptr));
        dpt->Signature = dpt->valid_signature();
        dpt->Length =
            static_cast<uint16_t>(sizeof(pointer_table) + (sizeof(datagram_ptr) * dg_count));

        const auto size = static_cast<size_type>(table_offset + dpt->Length);
        auto* hdr = ::new (static_cast<void*>(buffer)) ntb::header<BIT_SIZE>{};
        hdr->Sequence = sequence_number;
        hdr->BlockLength = size;
        hdr->NdpIndex = table_offset;
        return {buffer, size};
    }

  private:
    using datagram_ptr = ntb::datagram_ptr<BIT_SIZE>;
    using pointer_table = ntb::datagram_pointer_table<BIT_SIZE>;
    // the size of the table must fit its 16-bit Length, in both formats
    static constexpr size_t MAX_DATAGRAMS =
        (std::numeric_limits<uint16_t>::max() - sizeof(pointer_table)) / sizeof(datagram_ptr);

    [[nodiscard]] static size_type end_of(const std::span<uint8_t>& buffer, const limits& value)
    {
        const auto size = std::min<size_t>(buffer.size(), value.max_size);
        return static_cast<size_type>(size - (size % 4U)); // keeps the saved pointers aligned
    }
    [[nodiscard]] static uint16_t count_limit(const limits& value)
    {
        return static_cast<uint16_t>((value.max_datagrams == 0)
                                         ? MAX_DATAGRAMS
                                         : std::min<size_t>(value.max_datagrams, MAX_DATAGRAMS));
    }

    tx_ntb(size_type end, uint16_t max_count, uint16_t sequence)
        : end_(end),
          tail_(static_cast<size_type>(sizeof(ntb::header<BIT_SIZE>))),
          sequence_(sequence),
          max_count_(max_count)
    {
        static_assert((sizeof(tx_ntb) <= sizeof(ntb::header<BIT_SIZE>)) and
                          (alignof(tx_ntb) <= alignof(uint32_t)),
                      "it must fit in the place of the header");
    }

    [[nodiscard]] uint8_t* data()
    {
        // NOLINTNEXTLINE(*-type-reinterpret-cast)
        return std::assume_aligned<alignof(uint32_t)>(reinterpret_cast<uint8_t*>(this));
    }
    [[nodiscard]] size_type tail() const { return tail_; }
    [[nodiscard]] uint16_t count() const { return count_; }
    /// @return the offset of the pointer that was saved last
    [[nodiscard]] size_t pointers_offset() const
    {
        return end_ - (sizeof(datagram_ptr) * count());
    }
    [[nodiscard]] bool fits(size_t sz) const
    {
        // the table holds a null element besides the datagrams' pointers
        const size_t used = tail() + sizeof(pointer_table) + sizeof(datagram_ptr);
        const size_t end = pointers_offset();
        // the free space is a multiple of 4, so the datagram's padding fits as well
        return (count() < max_count_) and (used <= end) and (sz <= (end - used));
    }

    // the NTB is at the start of a 32-bit aligned buffer
    size_type end_;  // the end of the usable space, with the size limit applied
    size_type tail_; // the offset of the next datagram
    uint16_t sequence_;
    uint16_t count_{};
    uint16_t max_count_;
};

/// @brief  A received NTB that is being consumed, e.g. in a slot of a stream. The object lives in
///         the buffer itself, in the place of the NTB header, so it takes no other memory:
///         @ref open() validates the NTB, and replaces its header. It keeps no record of who owns
///         the buffer, that's its user's job.
/// @tparam BIT_SIZE: the bit size of the NTB format (16 or 32)
template <size_t BIT_SIZE>
class rx_ntb
{
  public:
    using size_type = ntb_layout<BIT_SIZE>::size_type;

    /// @brief  Validates the received data, and starts consuming it, at its first datagram.
    ///         **This overwrites the NTB header**, so the same data can't be opened again.
    /// @param  received: the received data, which holds one NTB, or several concatenated ones. It
    ///         must stay valid while it's consumed, and its size must fit the NTB format's sizes
    /// @return the NTB at the start of the data, or nullptr if it's invalid (it's unchanged then)
    [[nodiscard]] static rx_ntb* open(const std::span<uint8_t>& received)
    {
        assert(received.size() <= std::numeric_limits<size_type>::max());
        if (not is_valid_ntb<BIT_SIZE>(received))
        {
            return nullptr;
        }
        // the header is gone once the object is constructed
        const auto* hdr = std_layout_cast<const ntb::header<BIT_SIZE>*>(received.data());
        const size_type block_length = hdr->BlockLength;
        const size_type table_offset = hdr->NdpIndex;
        return ::new (static_cast<void*>(received.data()))
            rx_ntb(static_cast<size_type>(received.size()), block_length, table_offset);
    }

    // bound to its place in the buffer
    rx_ntb(const rx_ntb&) = delete;
    rx_ntb& operator=(const rx_ntb&) = delete;
    rx_ntb(rx_ntb&&) = delete;
    rx_ntb& operator=(rx_ntb&&) = delete;
    ~rx_ntb() = default;

    /// @return the current datagram
    [[nodiscard]] std::span<const uint8_t> datagram() const
    {
        // datagram indexes are relative to the start of the NTB they belong to
        const auto& dg = table().Datagram[static_cast<uint16_t>(index_)];
        return {
            data() + static_cast<size_type>(dg.DatagramIndex),
            static_cast<size_type>(dg.DatagramLength),
        };
    }

    /// @brief  Advances to the next datagram in the received data, if any.
    /// @return the NTB that holds the next datagram: this one, or the one concatenated to it (then
    ///         this one is done); nullptr if there are no more datagrams left
    [[nodiscard]] rx_ntb* next()
    {
        // advance to the next datagram in the pointer table, a null element ends it
        if (const auto next_index = static_cast<uint16_t>(static_cast<uint16_t>(index_) + 1U);
            table().Datagram[next_index].DatagramIndex != 0)
        {
            index_ = next_index;
            return this;
        }
        // advance to the next datagram pointer table
        // the validated NTB has at least one datagram in each table
        if (const size_type next_table = table().NextNdpIndex; next_table != 0)
        {
            table_offset_ = next_table;
            index_ = uint16_t{0};
            return this;
        }
        // advance to the next NTB if: block length is valid,
        // enough length left in the buffer, and the next NTB checks out as valid
        const size_type block_length = block_length_;
        const size_type received = received_;
        if ((block_length < ntb::min_size<BIT_SIZE>()) or (block_length >= received))
        {
            return nullptr;
        }
        // NOLINTNEXTLINE(*-type-reinterpret-cast)
        return open({
            reinterpret_cast<uint8_t*>(this) + block_length,
            static_cast<size_t>(received - block_length),
        });
    }

  private:
    rx_ntb(size_type received, size_type block_length, size_type table_offset)
        : received_(received),
          block_length_(block_length),
          table_offset_(table_offset),
          index_(uint16_t{0})
    {
        static_assert((sizeof(rx_ntb) <= sizeof(ntb::header<BIT_SIZE>)) and (alignof(rx_ntb) == 1),
                      "it must fit in the place of the header");
    }

    [[nodiscard]] const uint8_t* data() const
    {
        // NOLINTNEXTLINE(*-type-reinterpret-cast)
        return reinterpret_cast<const uint8_t*>(this);
    }
    [[nodiscard]] const ntb::datagram_pointer_table<BIT_SIZE>& table() const
    {
        return *std_layout_cast<const ntb::datagram_pointer_table<BIT_SIZE>*>(
            data() + static_cast<size_type>(table_offset_));
    }

    // byte aligned integers, that may alias the header: a concatenated NTB may start anywhere
    le_uint_t<BIT_SIZE> received_; // the size of the received data, from the start of this NTB
    le_uint_t<BIT_SIZE> block_length_;
    le_uint_t<BIT_SIZE> table_offset_; // the current table
    le_uint16_t index_;                // the current datagram in the table
};

} // namespace usb::cdc::ncm
