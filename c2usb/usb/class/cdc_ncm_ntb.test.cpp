// SPDX-License-Identifier: MPL-2.0
#include "usb/class/cdc_ncm_ntb.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include "c2usb.hpp"
#include "test_framework.hpp"
#include "usb/class/cdc.hpp"
#include <type_traits>

// ---------------------------------------------------------------------------
// NTB byte-level builder helpers
// ---------------------------------------------------------------------------
//
// CDC NCM 1.0 on-wire layouts:
//
// NTB-16 header (NTH16) - 12 bytes:
//   Signature    [0..3]  "NCMH"
//   HeaderLength [4..5]  = 12 (0x000C)
//   Sequence     [6..7]
//   BlockLength  [8..9]  (total NTB size, needn't be aligned)
//   NdpIndex     [10..11] (offset of first NDP, must be >= 12)
//
// NTB-32 header (NTH32) - 16 bytes:
//   Signature    [0..3]  "ncmh"
//   HeaderLength [4..5]  = 16 (0x0010)
//   Sequence     [6..7]
//   BlockLength  [8..11]
//   NdpIndex     [12..15]
//
// NDP-16 - base 8 bytes then datagram_ptr entries (each 4 bytes):
//   Signature    [0..3]  "NCM0"
//   Length       [4..5]  (total NDP size including null terminator)
//   NextNdpIndex [6..7]  (0 = last)
//   Datagram[0]  [8..11] (first datagram_ptr: Index[2]+Length[2])
//   ...
//   Datagram[N]  = {0,0}  (null terminator)
//
//   sizeof(datagram_pointer_table<16>) == 12  (base 8 + one Datagram entry 4)
//   "ndp_base_size" (offset of Datagram[0]) = 8
//
// NDP-32 - base 16 bytes then datagram_ptr entries (each 8 bytes):
//   Signature    [0..3]  "ncm0"
//   Length       [4..5]
//   Reserved     [6..7]  (reserved_t<2>)
//   NextNdpIndex [8..11]
//   Reserved     [12..15] (reserved_t<4>)
//   Datagram[0]  [16..23]
//   ...
//
//   sizeof(datagram_pointer_table<32>) == 24  (base 16 + one Datagram entry 8)
//   "ndp_base_size" (offset of Datagram[0]) = 16
//
// DATAGRAM_MIN_LENGTH = 14
//
// ---------------------------------------------------------------------------

namespace
{

template <typename T>
void write_le(uint8_t* p, T val)
{
    static_assert(std::is_unsigned_v<T>);
    for (size_t i = 0; i < sizeof(T); ++i)
    {
        p[i] = static_cast<uint8_t>(val & 0xFF);
        val >>= 8;
    }
}

template <size_t BIT_SIZE>
struct ntb_traits;

template <>
struct ntb_traits<16>
{
    using index_t = uint16_t;
    static constexpr size_t header_size = 12;
    static constexpr size_t ndp_index_offset = 10;
    // Offset of Datagram[0] within the NDP structure
    static constexpr size_t ndp_datagram_offset = 8;
    static constexpr size_t datagram_ptr_size = 4;

    static void write_header(uint8_t* buf, uint16_t seq, index_t block_len, index_t ndp_idx)
    {
        buf[0] = 'N';
        buf[1] = 'C';
        buf[2] = 'M';
        buf[3] = 'H';
        write_le<uint16_t>(buf + 4, static_cast<uint16_t>(header_size));
        write_le<uint16_t>(buf + 6, seq);
        write_le<uint16_t>(buf + 8, static_cast<uint16_t>(block_len));
        write_le<uint16_t>(buf + 10, static_cast<uint16_t>(ndp_idx));
    }

    // Write an NDP at offset `off`.
    // `dgs` = list of {DatagramIndex, DatagramLength} pairs, terminator added automatically.
    // Returns number of bytes written (== NDP Length field value).
    static size_t write_ndp(uint8_t* buf, size_t off, index_t next_ndp,
                            std::span<const std::pair<index_t, index_t>> dgs)
    {
        uint16_t n = static_cast<uint16_t>(dgs.size());
        uint16_t length = static_cast<uint16_t>(
            ndp_datagram_offset + datagram_ptr_size * (n + 1)); // +1 for null terminator
        uint8_t* p = buf + off;
        p[0] = 'N';
        p[1] = 'C';
        p[2] = 'M';
        p[3] = '0';
        write_le<uint16_t>(p + 4, length);
        write_le<uint16_t>(p + 6, static_cast<uint16_t>(next_ndp)); // NextNdpIndex
        // Datagram[0] starts at offset 8
        size_t dp_off = ndp_datagram_offset;
        for (auto& [idx, len] : dgs)
        {
            write_le<uint16_t>(p + dp_off, static_cast<uint16_t>(idx));
            write_le<uint16_t>(p + dp_off + 2, static_cast<uint16_t>(len));
            dp_off += datagram_ptr_size;
        }
        // null terminator
        write_le<uint16_t>(p + dp_off, 0);
        write_le<uint16_t>(p + dp_off + 2, 0);
        return length;
    }
};

template <>
struct ntb_traits<32>
{
    using index_t = uint32_t;
    static constexpr size_t header_size = 16;
    static constexpr size_t ndp_index_offset = 12;
    // Offset of Datagram[0] within the NDP-32 structure
    // Layout: sig[4]+Len[2]+Reserved[2]+Next[4]+Reserved[4] = 16
    static constexpr size_t ndp_datagram_offset = 16;
    static constexpr size_t datagram_ptr_size = 8;

    static void write_header(uint8_t* buf, uint16_t seq, index_t block_len, index_t ndp_idx)
    {
        buf[0] = 'n';
        buf[1] = 'c';
        buf[2] = 'm';
        buf[3] = 'h';
        write_le<uint16_t>(buf + 4, static_cast<uint16_t>(header_size));
        write_le<uint16_t>(buf + 6, seq);
        write_le<uint32_t>(buf + 8, block_len);
        write_le<uint32_t>(buf + 12, ndp_idx);
    }

    static size_t write_ndp(uint8_t* buf, size_t off, index_t next_ndp,
                            std::span<const std::pair<index_t, index_t>> dgs)
    {
        uint32_t n = static_cast<uint32_t>(dgs.size());
        uint16_t length = static_cast<uint16_t>(ndp_datagram_offset + datagram_ptr_size * (n + 1));
        uint8_t* p = buf + off;
        p[0] = 'n';
        p[1] = 'c';
        p[2] = 'm';
        p[3] = '0';
        write_le<uint16_t>(p + 4, length);
        write_le<uint16_t>(p + 6, 0);        // Reserved6 (2 bytes)
        write_le<uint32_t>(p + 8, next_ndp); // NextNdpIndex
        write_le<uint32_t>(p + 12, 0);       // Reserved12 (4 bytes)
        // Datagram[0] starts at offset 16
        size_t dp_off = ndp_datagram_offset;
        for (auto& [idx, len] : dgs)
        {
            write_le<uint32_t>(p + dp_off, idx);
            write_le<uint32_t>(p + dp_off + 4, len);
            dp_off += datagram_ptr_size;
        }
        // null terminator
        write_le<uint32_t>(p + dp_off, 0);
        write_le<uint32_t>(p + dp_off + 4, 0);
        return length;
    }
};

// Minimum datagram size per spec
static constexpr size_t DG_MIN = 14;
// Datagram payload used in builders (>= DG_MIN, 4-byte aligned for convenience)
static constexpr size_t DG_SIZE = 20;

// ---- Static layout assertions -------------------------------------------

static_assert(sizeof(usb::cdc::ncm::ntb::header<16>) == 12);
static_assert(sizeof(usb::cdc::ncm::ntb::header<32>) == 16);
static_assert(sizeof(usb::cdc::ncm::ntb::datagram_pointer_table<16>) == 12);
static_assert(sizeof(usb::cdc::ncm::ntb::datagram_pointer_table<32>) == 24);
static_assert(sizeof(usb::cdc::ncm::ntb::datagram_ptr<16>) == 4);
static_assert(sizeof(usb::cdc::ncm::ntb::datagram_ptr<32>) == 8);
// Verify our Datagram offset constants match the struct layout
static_assert(offsetof(usb::cdc::ncm::ntb::datagram_pointer_table<16>, Datagram) ==
              ntb_traits<16>::ndp_datagram_offset);
static_assert(offsetof(usb::cdc::ncm::ntb::datagram_pointer_table<32>, Datagram) ==
              ntb_traits<32>::ndp_datagram_offset);

// ---- NTB factory functions -----------------------------------------------

// Layout: | header | datagram | NDP |  (NDP at end)
template <size_t BIT_SIZE>
std::vector<uint8_t> make_ntb_ndp_at_end()
{
    using T = ntb_traits<BIT_SIZE>;
    using idx_t = T::index_t;

    idx_t dg_off = static_cast<idx_t>(T::header_size);
    idx_t ndp_off = static_cast<idx_t>(T::header_size + DG_SIZE);
    size_t ndp_len = T::ndp_datagram_offset + 2 * T::datagram_ptr_size; // 1 dg + terminator
    idx_t block_len = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(ndp_off + ndp_len));

    std::vector<uint8_t> buf(block_len, 0);
    T::write_header(buf.data(), 0, block_len, ndp_off);

    std::pair<idx_t, idx_t> dg{dg_off, static_cast<idx_t>(DG_SIZE)};
    T::write_ndp(buf.data(), ndp_off, 0, std::span<const std::pair<idx_t, idx_t>>(&dg, 1));
    return buf;
}

// Layout: | header | NDP | datagram |  (NDP at front, right after header)
template <size_t BIT_SIZE>
std::vector<uint8_t> make_ntb_ndp_at_front()
{
    using T = ntb_traits<BIT_SIZE>;
    using idx_t = T::index_t;

    idx_t ndp_off = static_cast<idx_t>(T::header_size);
    size_t ndp_len = T::ndp_datagram_offset + 2 * T::datagram_ptr_size; // 1 dg + terminator
    idx_t dg_off = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(ndp_off + ndp_len));
    idx_t block_len = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(dg_off + DG_SIZE));

    std::vector<uint8_t> buf(block_len, 0);
    T::write_header(buf.data(), 0, block_len, ndp_off);

    std::pair<idx_t, idx_t> dg{dg_off, static_cast<idx_t>(DG_SIZE)};
    T::write_ndp(buf.data(), ndp_off, 0, std::span<const std::pair<idx_t, idx_t>>(&dg, 1));
    return buf;
}

// Layout: | header | dg0 | NDP | dg1 |  (NDP in middle, NDP has two datagrams)
template <size_t BIT_SIZE>
std::vector<uint8_t> make_ntb_ndp_in_middle()
{
    using T = ntb_traits<BIT_SIZE>;
    using idx_t = T::index_t;

    idx_t dg0_off = static_cast<idx_t>(T::header_size);
    idx_t ndp_off = static_cast<idx_t>(dg0_off + DG_SIZE);
    size_t ndp_len = T::ndp_datagram_offset + 3 * T::datagram_ptr_size; // 2 dgs + terminator
    idx_t dg1_off = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(ndp_off + ndp_len));
    idx_t block_len = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(dg1_off + DG_SIZE));

    std::vector<uint8_t> buf(block_len, 0);
    T::write_header(buf.data(), 0, block_len, ndp_off);

    std::array<std::pair<idx_t, idx_t>, 2> dgs{{
        {dg0_off, static_cast<idx_t>(DG_SIZE)},
        {dg1_off, static_cast<idx_t>(DG_SIZE)},
    }};
    T::write_ndp(buf.data(), ndp_off, 0, std::span<const std::pair<idx_t, idx_t>>(dgs));
    return buf;
}

// Layout: | header | dg0 | NDP0->NDP1 | dg1 |  (two chained NDPs, one datagram each)
template <size_t BIT_SIZE>
std::vector<uint8_t> make_ntb_two_ndps()
{
    using T = ntb_traits<BIT_SIZE>;
    using idx_t = T::index_t;

    size_t ndp_single_len = T::ndp_datagram_offset + 2 * T::datagram_ptr_size; // 1 dg + terminator

    idx_t dg0_off = static_cast<idx_t>(T::header_size);
    idx_t ndp0_off = static_cast<idx_t>(dg0_off + DG_SIZE);
    idx_t ndp1_off = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(ndp0_off + ndp_single_len));
    idx_t dg1_off = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(ndp1_off + ndp_single_len));
    idx_t block_len = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(dg1_off + DG_SIZE));

    std::vector<uint8_t> buf(block_len, 0);
    T::write_header(buf.data(), 0, block_len, ndp0_off);

    std::pair<idx_t, idx_t> dg0{dg0_off, static_cast<idx_t>(DG_SIZE)};
    T::write_ndp(buf.data(), ndp0_off, ndp1_off, std::span<const std::pair<idx_t, idx_t>>(&dg0, 1));

    std::pair<idx_t, idx_t> dg1{dg1_off, static_cast<idx_t>(DG_SIZE)};
    T::write_ndp(buf.data(), ndp1_off, 0, std::span<const std::pair<idx_t, idx_t>>(&dg1, 1));
    return buf;
}

// Layout: | header | dg0 | NDP0 | dg1 | NDP1 |, with NDP0 <-> NDP1 circularly
// referencing each other via NextNdpIndex (simulates a malicious/corrupt NTB
// attempting to trigger an infinite traversal loop, i.e. a DoS attack).
template <size_t BIT_SIZE>
std::vector<uint8_t> make_ntb_circular_ndps()
{
    using T = ntb_traits<BIT_SIZE>;
    using idx_t = T::index_t;

    size_t ndp_single_len = T::ndp_datagram_offset + 2 * T::datagram_ptr_size; // 1 dg + terminator

    idx_t dg0_off = static_cast<idx_t>(T::header_size);
    idx_t ndp0_off = static_cast<idx_t>(dg0_off + DG_SIZE);
    idx_t dg1_off = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(ndp0_off + ndp_single_len));
    idx_t ndp1_off = static_cast<idx_t>(dg1_off + DG_SIZE);
    idx_t block_len = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(ndp1_off + ndp_single_len));

    std::vector<uint8_t> buf(block_len, 0);
    T::write_header(buf.data(), 0, block_len, ndp0_off);

    std::pair<idx_t, idx_t> dg0{dg0_off, static_cast<idx_t>(DG_SIZE)};
    // NDP0 points forward to NDP1
    T::write_ndp(buf.data(), ndp0_off, ndp1_off, std::span<const std::pair<idx_t, idx_t>>(&dg0, 1));

    std::pair<idx_t, idx_t> dg1{dg1_off, static_cast<idx_t>(DG_SIZE)};
    // NDP1 points backward to NDP0, forming a cycle
    T::write_ndp(buf.data(), ndp1_off, ndp0_off, std::span<const std::pair<idx_t, idx_t>>(&dg1, 1));
    return buf;
}

// NDP with zero datagrams (only null terminator entry)
template <size_t BIT_SIZE>
std::vector<uint8_t> make_ntb_empty_ndp()
{
    using T = ntb_traits<BIT_SIZE>;
    using idx_t = T::index_t;

    idx_t ndp_off = static_cast<idx_t>(T::header_size);
    size_t ndp_len = T::ndp_datagram_offset + T::datagram_ptr_size; // 0 dgs + terminator
    idx_t block_len = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(ndp_off + ndp_len));

    std::vector<uint8_t> buf(block_len, 0);
    T::write_header(buf.data(), 0, block_len, ndp_off);
    T::write_ndp(buf.data(), ndp_off, 0, std::span<const std::pair<idx_t, idx_t>>{});
    return buf;
}

std::span<uint8_t> as_buffer(std::vector<uint32_t>& storage)
{
    return {c2usb::std_layout_cast<uint8_t*>(storage.data()), storage.size() * sizeof(uint32_t)};
}

// Helper: copy `ntb` into a buffer, and open it there.
// Returns {pointer to the NTB, storage} - storage must outlive the NTB.
template <size_t BIT_SIZE>
auto make_rx_ntb(const std::vector<uint8_t>& ntb)
{
    auto storage = std::make_shared<std::vector<uint32_t>>(
        c2usb::aligned_size<uint32_t>(ntb.size()) / sizeof(uint32_t), 0u);
    std::memcpy(storage->data(), ntb.data(), ntb.size());
    auto* rx = usb::cdc::ncm::rx_ntb<BIT_SIZE>::open(as_buffer(*storage).first(ntb.size()));
    CHECK(rx != nullptr);
    return std::pair{rx, storage};
}

// Helper: return the current datagram, and advance past it; empty at the end.
template <size_t BIT_SIZE>
std::span<const uint8_t> next_datagram(usb::cdc::ncm::rx_ntb<BIT_SIZE>*& rx)
{
    if (rx == nullptr)
    {
        return {};
    }
    const auto dg = rx->datagram();
    rx = rx->next();
    return dg;
}

// Helper: create a tx_ntb in a buffer of `size` bytes, which also limits the NTB.
// Returns {reference to the NTB, storage} - storage must outlive the NTB.
template <size_t BIT_SIZE>
auto make_tx_ntb(size_t size, uint16_t max_datagrams = 0)
{
    using ntb_t = usb::cdc::ncm::tx_ntb<BIT_SIZE>;
    size = c2usb::aligned_size<uint32_t>(size);
    auto storage = std::make_shared<std::vector<uint32_t>>(size / sizeof(uint32_t), 0u);
    if (storage->data() == nullptr)
    {
        // rules out an empty buffer, which GCC warns about in release builds
        std::abort();
    }
    auto& tx =
        ntb_t::create(as_buffer(*storage), {static_cast<ntb_t::size_type>(size), max_datagrams}, 0);
    return std::pair<ntb_t&, decltype(storage)>{tx, storage};
}

// Helper: drain all datagrams into a vector of byte vectors.
template <size_t BIT_SIZE>
std::vector<std::vector<uint8_t>> drain_rx(usb::cdc::ncm::rx_ntb<BIT_SIZE>*& rx)
{
    std::vector<std::vector<uint8_t>> result;
    for (auto dg = next_datagram(rx); not dg.empty(); dg = next_datagram(rx))
    {
        result.emplace_back(dg.begin(), dg.end());
    }
    return result;
}

using ntb16 = std::integral_constant<size_t, 16>;
using ntb32 = std::integral_constant<size_t, 32>;

template <size_t BIT_SIZE>
uint16_t ntb_sequence(const std::span<const uint8_t>& ntb)
{
    return c2usb::std_layout_cast<const usb::cdc::ncm::ntb::header<BIT_SIZE>*>(ntb.data())
        ->Sequence;
}

template <typename TNtb>
bool append_filled(TNtb& tx, uint8_t fill)
{
    std::array<uint8_t, DG_SIZE> dg{};
    dg.fill(fill);
    return tx.append_datagram(dg.begin(), dg.end());
}

template <size_t BIT_SIZE>
std::vector<std::vector<uint8_t>> rx_roundtrip(std::span<const uint8_t> ntb)
{
    std::vector<uint8_t> ntb_copy(ntb.begin(), ntb.end());
    auto [rx, rx_storage] = make_rx_ntb<BIT_SIZE>(ntb_copy);
    return drain_rx(rx);
}

} // namespace

SUITE(cdc_ncm_ntb)
{
    // =======================================================================
    // VALID NTBs
    // =======================================================================

    TEMPLATE_TEST_CASE("valid NTB: NDP at end", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEMPLATE_TEST_CASE("valid NTB: NDP at front", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_ndp_at_front<BIT_SIZE>();
        CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEMPLATE_TEST_CASE("valid NTB: NDP in middle with two datagrams", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_ndp_in_middle<BIT_SIZE>();
        CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEMPLATE_TEST_CASE("valid NTB: two chained NDPs", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_two_ndps<BIT_SIZE>();
        CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // Span larger than BlockLength is fine (host-side receive buffer scenario)
    TEMPLATE_TEST_CASE("valid NTB: span larger than BlockLength", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        buf.resize(buf.size() + 64, 0);
        CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // =======================================================================
    // INVALID NTBs
    // =======================================================================

    // --- Header signature ---------------------------------------------------

    TEMPLATE_TEST_CASE("invalid NTB: wrong header signature", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        buf[0] = 'X';
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEST_CASE("invalid: NTB16 buffer rejected as NTB32")
    {
        auto buf = make_ntb_ndp_at_end<16>();
        CHECK(
            not usb::cdc::ncm::is_valid_ntb<32>(std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEST_CASE("invalid: NTB32 buffer rejected as NTB16")
    {
        auto buf = make_ntb_ndp_at_end<32>();
        CHECK(
            not usb::cdc::ncm::is_valid_ntb<16>(std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // --- HeaderLength -------------------------------------------------------

    TEMPLATE_TEST_CASE("invalid NTB: wrong HeaderLength", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        // HeaderLength at [4..5]
        write_le<uint16_t>(buf.data() + 4, static_cast<uint16_t>(T::header_size - 2));
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // --- BlockLength alignment ----------------------------------------------

    // NCM 1.0 requires alignment for wNdpIndex, not for wBlockLength:
    // Linux sets it to the end of the last datagram when it doesn't pad the NTB
    TEMPLATE_TEST_CASE("valid NTB: BlockLength not multiple of 4", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        using index_t = T::index_t;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        // Make BlockLength non-aligned; grow span to match
        auto bl = static_cast<index_t>(buf.size() + 1);
        buf.push_back(0);
        write_le<index_t>(buf.data() + 8, bl);
        CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // --- BlockLength vs span ------------------------------------------------

    TEMPLATE_TEST_CASE("invalid NTB: BlockLength exceeds span", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size() - 4)));
    };

    // --- NdpIndex location --------------------------------------------------

    TEMPLATE_TEST_CASE("invalid NTB: NdpIndex inside header (too small)", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        using index_t = T::index_t;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        // set NdpIndex to 4, which is < header_size
        write_le<index_t>(buf.data() + T::ndp_index_offset, 4);
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEMPLATE_TEST_CASE("invalid NTB: NDP extends beyond span", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        using index_t = T::index_t;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        // Point NdpIndex to the very last byte - NDP base won't fit
        write_le<index_t>(buf.data() + T::ndp_index_offset, static_cast<index_t>(buf.size() - 1));
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // --- NDP signature ------------------------------------------------------

    TEMPLATE_TEST_CASE("invalid NTB: wrong NDP signature", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        // NDP starts right after the header and the datagram
        buf[ntb_traits<BIT_SIZE>::header_size + DG_SIZE] = 'X';
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // --- NDP Length ---------------------------------------------------------

    TEMPLATE_TEST_CASE("invalid NTB: NDP Length too small", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        // NDP right after the datagram; Length at NDP+4
        // Minimum valid Length = ndp_datagram_offset + datagram_ptr_size
        // Write ndp_datagram_offset, which is below the minimum
        size_t ndp_off = T::header_size + DG_SIZE;
        write_le<uint16_t>(buf.data() + ndp_off + 4, static_cast<uint16_t>(T::ndp_datagram_offset));
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEMPLATE_TEST_CASE("invalid NTB: NDP Length makes NDP extend past BlockLength", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        auto buf = make_ntb_ndp_at_end<BIT_SIZE>();
        size_t ndp_off = T::header_size + DG_SIZE;
        auto big = static_cast<uint16_t>(buf.size() + T::datagram_ptr_size);
        write_le<uint16_t>(buf.data() + ndp_off + 4, big);
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // --- Datagram pointer checks --------------------------------------------

    // The "NDP at front" layout puts the NDP right after the header, so we
    // can easily address Datagram[0] and the terminator.

    TEMPLATE_TEST_CASE("invalid NTB: datagram DatagramIndex inside header", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        using index_t = T::index_t;
        auto buf = make_ntb_ndp_at_front<BIT_SIZE>();
        // NDP right after the header, Datagram[0] at NDP + ndp_datagram_offset
        constexpr size_t dg_ptr_off = T::header_size + T::ndp_datagram_offset;
        // DatagramIndex = 4 < header_size
        write_le<index_t>(buf.data() + dg_ptr_off, 4);
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEMPLATE_TEST_CASE("invalid NTB: datagram extends beyond BlockLength", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        using index_t = T::index_t;
        auto buf = make_ntb_ndp_at_front<BIT_SIZE>();
        constexpr size_t dg_ptr_off = T::header_size + T::ndp_datagram_offset;
        // DatagramLength follows DatagramIndex
        write_le<index_t>(buf.data() + dg_ptr_off + sizeof(index_t),
                          static_cast<index_t>(buf.size() + T::datagram_ptr_size));
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEMPLATE_TEST_CASE("invalid NTB: DatagramLength below minimum (14)", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        using index_t = T::index_t;
        auto buf = make_ntb_ndp_at_front<BIT_SIZE>();
        constexpr size_t dg_ptr_off = T::header_size + T::ndp_datagram_offset;
        // 8 < DG_MIN=14
        write_le<index_t>(buf.data() + dg_ptr_off + sizeof(index_t), 8);
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    TEMPLATE_TEST_CASE("invalid NTB: null terminator missing", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using T = ntb_traits<BIT_SIZE>;
        auto buf = make_ntb_ndp_at_front<BIT_SIZE>();
        // terminator (Datagram[1]) follows Datagram[0]
        constexpr size_t term_off = T::header_size + T::ndp_datagram_offset + T::datagram_ptr_size;
        buf[term_off] = 0x10; // non-zero DatagramIndex
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // --- Chained NDP signature check ----------------------------------------

    TEMPLATE_TEST_CASE("invalid NTB: second NDP has wrong signature", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_two_ndps<BIT_SIZE>();
        // Compute NDP1 offset, matching make_ntb_two_ndps<BIT_SIZE> layout
        constexpr size_t ndp0_off = ntb_traits<BIT_SIZE>::header_size + DG_SIZE;
        constexpr size_t ndp0_len =
            ntb_traits<BIT_SIZE>::ndp_datagram_offset + 2 * ntb_traits<BIT_SIZE>::datagram_ptr_size;
        constexpr size_t ndp1_off = c2usb::aligned_size<uint32_t>(ndp0_off + ndp0_len);
        buf[ndp1_off] = 'X';
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // An NTB with an NDP containing no datagrams has nothing to process,
    // so is_valid_ntb correctly rejects it.
    TEMPLATE_TEST_CASE("invalid NTB: NDP with no datagrams", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_empty_ndp<BIT_SIZE>();
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // Circular NextNdpIndex references must be rejected instead of causing an
    // unbounded traversal loop (DoS via crafted/corrupt NTB).
    TEMPLATE_TEST_CASE("invalid NTB: circular NDP chain does not cause infinite loop", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto buf = make_ntb_circular_ndps<BIT_SIZE>();
        CHECK(not usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(
            std::span<const uint8_t>(buf.data(), buf.size())));
    };

    // =======================================================================
    // rx_ntb - extract datagrams from builder-constructed NTBs
    // =======================================================================
    //
    // datagram() returns spans into the received data, so the
    // NTB bytes must reside in the rx_ntb's buffer (use make_rx_ntb helper).

    TEMPLATE_TEST_CASE("rx_ntb: NDP at end, one datagram", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto ntb = make_ntb_ndp_at_end<BIT_SIZE>();
        auto [rx, storage] = make_rx_ntb<BIT_SIZE>(ntb);

        // The datagram lives at header_size offset, length DG_SIZE, content all zeros
        auto dg = next_datagram(rx);
        CHECK(dg.size() == DG_SIZE);
        CHECK(std::ranges::all_of(dg, [](uint8_t b) { return b == 0; }));
        CHECK(next_datagram(rx).empty());
    };

    TEMPLATE_TEST_CASE("rx_ntb: NDP at front, one datagram", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto ntb = make_ntb_ndp_at_front<BIT_SIZE>();
        auto [rx, storage] = make_rx_ntb<BIT_SIZE>(ntb);

        auto dg = next_datagram(rx);
        CHECK(dg.size() == DG_SIZE);
        CHECK(std::ranges::all_of(dg, [](uint8_t b) { return b == 0; }));
        CHECK(next_datagram(rx).empty());
    };

    TEMPLATE_TEST_CASE("rx_ntb: NDP in middle, two datagrams", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto ntb = make_ntb_ndp_in_middle<BIT_SIZE>();
        auto [rx, storage] = make_rx_ntb<BIT_SIZE>(ntb);

        auto dg0 = next_datagram(rx);
        CHECK(dg0.size() == DG_SIZE);
        auto dg1 = next_datagram(rx);
        CHECK(dg1.size() == DG_SIZE);
        CHECK(next_datagram(rx).empty());
    };

    TEMPLATE_TEST_CASE("rx_ntb: two chained NDPs, one datagram each", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto ntb = make_ntb_two_ndps<BIT_SIZE>();
        auto [rx, storage] = make_rx_ntb<BIT_SIZE>(ntb);

        auto dg0 = next_datagram(rx);
        CHECK(dg0.size() == DG_SIZE);
        auto dg1 = next_datagram(rx);
        CHECK(dg1.size() == DG_SIZE);
        CHECK(next_datagram(rx).empty());
    };

    // Verify that rx_ntb returns the exact bytes that were placed in the NTB.
    TEMPLATE_TEST_CASE("rx_ntb: datagram content is preserved", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using idx_t = ntb_traits<BIT_SIZE>::index_t;
        // Build NTB manually with distinct datagram content
        idx_t dg_off = static_cast<idx_t>(ntb_traits<BIT_SIZE>::header_size);
        idx_t ndp_off = static_cast<idx_t>(dg_off + DG_SIZE);
        size_t ndp_len =
            ntb_traits<BIT_SIZE>::ndp_datagram_offset + 2 * ntb_traits<BIT_SIZE>::datagram_ptr_size;
        idx_t block_len = static_cast<idx_t>(c2usb::aligned_size<uint32_t>(ndp_off + ndp_len));

        std::vector<uint8_t> ntb(block_len, 0);
        ntb_traits<BIT_SIZE>::write_header(ntb.data(), 0, block_len, ndp_off);
        // Fill datagram with recognizable pattern
        for (size_t i = 0; i < DG_SIZE; ++i)
        {
            ntb[dg_off + i] = static_cast<uint8_t>(i + 1);
        }
        std::pair<idx_t, idx_t> dg{dg_off, static_cast<idx_t>(DG_SIZE)};
        ntb_traits<BIT_SIZE>::write_ndp(ntb.data(), ndp_off, 0,
                                        std::span<const std::pair<idx_t, idx_t>>(&dg, 1));

        auto [rx, storage] = make_rx_ntb<BIT_SIZE>(ntb);
        auto popped = next_datagram(rx);
        CHECK(popped.size() == DG_SIZE);
        for (size_t i = 0; i < DG_SIZE; ++i)
        {
            CHECK(popped[i] == static_cast<uint8_t>(i + 1));
        }
        CHECK(next_datagram(rx).empty());
    };

    // A single OUT transfer may carry several NTBs back to back.
    TEMPLATE_TEST_CASE("rx_ntb: two concatenated NTBs, distinct content", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto ntb0 = make_ntb_ndp_in_middle<BIT_SIZE>();
        auto ntb1 = make_ntb_ndp_at_front<BIT_SIZE>();
        // tag each datagram's first byte, at its NTB-relative offset
        using T = ntb_traits<BIT_SIZE>;
        const size_t ntb0_dg1_off = c2usb::aligned_size<uint32_t>(
            T::header_size + DG_SIZE + T::ndp_datagram_offset + (3 * T::datagram_ptr_size));
        const size_t ntb1_dg_off = c2usb::aligned_size<uint32_t>(
            T::header_size + T::ndp_datagram_offset + (2 * T::datagram_ptr_size));
        ntb0[T::header_size] = 0xA0;
        ntb0[ntb0_dg1_off] = 0xA1;
        ntb1[ntb1_dg_off] = 0xB0;

        std::vector<uint8_t> both(ntb0);
        both.insert(both.end(), ntb1.begin(), ntb1.end());
        auto [rx, storage] = make_rx_ntb<BIT_SIZE>(both);

        auto dgs = drain_rx(rx);
        CHECK(dgs.size() == 3);
        if (dgs.size() == 3)
        {
            CHECK(dgs[0].size() == DG_SIZE);
            CHECK(dgs[0][0] == 0xA0);
            CHECK(dgs[1].size() == DG_SIZE);
            CHECK(dgs[1][0] == 0xA1);
            CHECK(dgs[2].size() == DG_SIZE);
            CHECK(dgs[2][0] == 0xB0);
        }
    };

    // =======================================================================
    // tx_ntb - construct NTBs and verify output
    // =======================================================================
    //
    // tx_ntb produces NDP-at-end layout: | header | datagrams | NDP |
    // BlockLength = NdpIndex + dpt->Length.

    TEMPLATE_TEST_CASE("tx_ntb: one datagram, output matches make_ntb_ndp_at_end", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        // make_ntb_ndp_at_end uses a zero-filled datagram of DG_SIZE bytes,
        // which is exactly what tx_ntb produces for a zero-filled append.
        auto expected = make_ntb_ndp_at_end<BIT_SIZE>();
        size_t page_bytes = expected.size();

        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(page_bytes);
        std::array<uint8_t, DG_SIZE> dg_data{};
        CHECK(tx.append_datagram(dg_data.begin(), dg_data.end()));
        auto ntb = tx.seal();

        CHECK(ntb.size() == expected.size());
        CHECK(std::ranges::equal(ntb, std::span<const uint8_t>(expected)));
    };

    TEMPLATE_TEST_CASE("tx_ntb: datagram too small is rejected", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(256);
        std::array<uint8_t, DG_MIN - 1> small{};
        CHECK(not tx.append_datagram(small.begin(), small.end()));
    };

    TEMPLATE_TEST_CASE("tx_ntb: datagram too large for remaining space is rejected", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        // Use a very small page: just enough for header + one DG_SIZE datagram + NDP
        auto expected = make_ntb_ndp_at_end<BIT_SIZE>();
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(expected.size());
        std::array<uint8_t, DG_SIZE> dg{};
        CHECK(tx.append_datagram(dg.begin(), dg.end()));     // first fits
        CHECK(not tx.append_datagram(dg.begin(), dg.end())); // second doesn't
    };

    TEMPLATE_TEST_CASE("tx_ntb: output is a valid NTB", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(256);
        std::array<uint8_t, DG_SIZE> dg{};
        tx.append_datagram(dg.begin(), dg.end());
        auto ntb = tx.seal();
        CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(ntb));
    };

    TEMPLATE_TEST_CASE("tx_ntb: output with two datagrams is a valid NTB", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(512);
        std::array<uint8_t, DG_SIZE> dg{};
        tx.append_datagram(dg.begin(), dg.end());
        tx.append_datagram(dg.begin(), dg.end());
        auto ntb = tx.seal();
        CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(ntb));
    };

    // --- allocate_datagram + commit_datagram ---------------------------------

    TEMPLATE_TEST_CASE("tx_ntb: allocate_datagram returns empty for too-small size", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(256);
        CHECK(tx.allocate_datagram(DG_MIN - 1).empty());
    };

    TEMPLATE_TEST_CASE("tx_ntb: allocate_datagram returns empty when no space", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto expected = make_ntb_ndp_at_end<BIT_SIZE>();
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(expected.size());
        auto span = tx.allocate_datagram(DG_SIZE);
        CHECK(not span.empty());
        tx.commit_datagram(span);
        CHECK(tx.allocate_datagram(DG_SIZE).empty());
    };

    TEMPLATE_TEST_CASE("tx_ntb: allocate_datagram returns empty when max_datagrams hit", ntb16,
                       ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(256, 1);
        auto span = tx.allocate_datagram(DG_SIZE);
        CHECK(not span.empty());
        tx.commit_datagram(span);
        CHECK(tx.allocate_datagram(DG_SIZE).empty());
    };

    TEMPLATE_TEST_CASE("tx_ntb: allocate+commit output matches make_ntb_ndp_at_end", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto expected = make_ntb_ndp_at_end<BIT_SIZE>();
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(expected.size());
        auto span = tx.allocate_datagram(DG_SIZE);
        CHECK(not span.empty());
        std::fill(span.begin(), span.end(), uint8_t{0});
        tx.commit_datagram(span);
        auto ntb = tx.seal();
        CHECK(ntb.size() == expected.size());
        CHECK(std::ranges::equal(ntb, std::span<const uint8_t>(expected)));
    };

    TEMPLATE_TEST_CASE("tx_ntb: allocate+commit two datagrams is a valid NTB", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(512);
        auto sp0 = tx.allocate_datagram(DG_SIZE);
        CHECK(not sp0.empty());
        tx.commit_datagram(sp0);
        auto sp1 = tx.allocate_datagram(DG_SIZE);
        CHECK(not sp1.empty());
        tx.commit_datagram(sp1);
        auto ntb = tx.seal();
        CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(ntb));
    };

    // =======================================================================
    // Round-trip: tx_ntb -> rx_ntb
    // =======================================================================
    //
    // Assemble an NTB with tx_ntb, feed the output into rx_ntb, verify all
    // popped datagrams equal the originally appended datagrams.

    TEMPLATE_TEST_CASE("round-trip: single datagram with known content", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        constexpr size_t page_size = 512;
        auto [tx, tx_storage] = make_tx_ntb<BIT_SIZE>(page_size);

        std::array<uint8_t, DG_SIZE> original{};
        for (size_t i = 0; i < DG_SIZE; ++i)
        {
            original[i] = static_cast<uint8_t>(0xA0 + i);
        }
        CHECK(tx.append_datagram(original.begin(), original.end()));
        auto ntb_span = tx.seal();

        // Copy into rx_ntb buffer
        std::vector<uint8_t> ntb_copy(ntb_span.begin(), ntb_span.end());
        auto [rx, rx_storage] = make_rx_ntb<BIT_SIZE>(ntb_copy);

        auto result = drain_rx(rx);
        CHECK(result.size() == 1u);
        CHECK(std::ranges::equal(result[0], original));
    };

    TEMPLATE_TEST_CASE("round-trip: two datagrams with distinct content", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        constexpr size_t page_size = 512;
        auto [tx, tx_storage] = make_tx_ntb<BIT_SIZE>(page_size);

        std::array<uint8_t, DG_SIZE> dg0{}, dg1{};
        for (size_t i = 0; i < DG_SIZE; ++i)
        {
            dg0[i] = static_cast<uint8_t>(0x11 + i);
            dg1[i] = static_cast<uint8_t>(0xAA - i);
        }
        CHECK(tx.append_datagram(dg0.begin(), dg0.end()));
        CHECK(tx.append_datagram(dg1.begin(), dg1.end()));
        auto ntb_span = tx.seal();

        std::vector<uint8_t> ntb_copy(ntb_span.begin(), ntb_span.end());
        auto [rx, rx_storage] = make_rx_ntb<BIT_SIZE>(ntb_copy);

        auto result = drain_rx(rx);
        CHECK(result.size() == 2u);
        CHECK(std::ranges::equal(result[0], dg0));
        CHECK(std::ranges::equal(result[1], dg1));
    };

    TEMPLATE_TEST_CASE("round-trip: max datagrams limited by max_datagrams", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        constexpr size_t page_size = 512;
        auto [tx, tx_storage] = make_tx_ntb<BIT_SIZE>(page_size, 2);

        std::array<uint8_t, DG_SIZE> dg{};
        CHECK(tx.append_datagram(dg.begin(), dg.end()));
        CHECK(tx.append_datagram(dg.begin(), dg.end()));
        CHECK(not tx.append_datagram(dg.begin(), dg.end())); // limit hit

        auto ntb_span = tx.seal();
        std::vector<uint8_t> ntb_copy(ntb_span.begin(), ntb_span.end());
        auto [rx, rx_storage] = make_rx_ntb<BIT_SIZE>(ntb_copy);
        auto result = drain_rx(rx);
        CHECK(result.size() == 2u);
    };

    TEMPLATE_TEST_CASE("round-trip: single datagram via allocate+commit", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        constexpr size_t page_size = 512;
        auto [tx, tx_storage] = make_tx_ntb<BIT_SIZE>(page_size);

        std::array<uint8_t, DG_SIZE> original{};
        for (size_t i = 0; i < DG_SIZE; ++i)
        {
            original[i] = static_cast<uint8_t>(0xA0 + i);
        }

        auto span = tx.allocate_datagram(DG_SIZE);
        CHECK(not span.empty());
        std::copy(original.begin(), original.end(), span.begin());
        tx.commit_datagram(span);
        auto ntb_span = tx.seal();

        std::vector<uint8_t> ntb_copy(ntb_span.begin(), ntb_span.end());
        auto [rx, rx_storage] = make_rx_ntb<BIT_SIZE>(ntb_copy);
        auto result = drain_rx(rx);
        CHECK(result.size() == 1u);
        CHECK(std::ranges::equal(result[0], original));
    };

    TEMPLATE_TEST_CASE("round-trip: two datagrams via allocate+commit with distinct content", ntb16,
                       ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        constexpr size_t page_size = 512;
        auto [tx, tx_storage] = make_tx_ntb<BIT_SIZE>(page_size);

        std::array<uint8_t, DG_SIZE> dg0{}, dg1{};
        for (size_t i = 0; i < DG_SIZE; ++i)
        {
            dg0[i] = static_cast<uint8_t>(0x11 + i);
            dg1[i] = static_cast<uint8_t>(0xAA - i);
        }

        auto sp0 = tx.allocate_datagram(DG_SIZE);
        CHECK(not sp0.empty());
        std::copy(dg0.begin(), dg0.end(), sp0.begin());
        tx.commit_datagram(sp0);

        auto sp1 = tx.allocate_datagram(DG_SIZE);
        CHECK(not sp1.empty());
        std::copy(dg1.begin(), dg1.end(), sp1.begin());
        tx.commit_datagram(sp1);

        auto ntb_span = tx.seal();
        std::vector<uint8_t> ntb_copy(ntb_span.begin(), ntb_span.end());
        auto [rx, rx_storage] = make_rx_ntb<BIT_SIZE>(ntb_copy);
        auto result = drain_rx(rx);
        CHECK(result.size() == 2u);
        CHECK(std::ranges::equal(result[0], dg0));
        CHECK(std::ranges::equal(result[1], dg1));
    };

    // =======================================================================
    // tx_ntb - the assembly of consecutive NTBs in the slots of a stream
    // =======================================================================

    TEMPLATE_TEST_CASE("tx_ntb: a buffer is used again after it's sealed, dirty contents and "
                       "all",
                       ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using ntb_t = usb::cdc::ncm::tx_ntb<BIT_SIZE>;
        std::vector<uint32_t> storage(64, 0xA5A5A5A5U);
        const auto buffer = as_buffer(storage);
        for (uint8_t i = 0; i < 6; ++i)
        {
            auto& tx = ntb_t::create(buffer, {256, 0}, i);
            CHECK(&ntb_t::in(buffer) == &tx);
            CHECK(tx.empty());
            CHECK(tx.sequence() == i);
            for (uint8_t dg = 0; dg <= i; ++dg)
            {
                CHECK(append_filled(tx, static_cast<uint8_t>(0x40 + i + dg)));
            }
            CHECK(not tx.empty());
            const auto ntb = tx.seal();
            CHECK(ntb.data() == buffer.data());
            CHECK(ntb_sequence<BIT_SIZE>(ntb) == i);
            CHECK(usb::cdc::ncm::is_valid_ntb<BIT_SIZE>(ntb));
            const auto dgs = rx_roundtrip<BIT_SIZE>(ntb);
            CHECK(dgs.size() == (i + 1U));
            for (uint8_t dg = 0; dg <= i; ++dg)
            {
                CHECK(
                    std::ranges::all_of(dgs[dg], [=](uint8_t b) { return b == (0x40 + i + dg); }));
            }
        }
    };

    TEMPLATE_TEST_CASE("tx_ntb: create() drops an NTB that isn't sealed", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using ntb_t = usb::cdc::ncm::tx_ntb<BIT_SIZE>;
        std::vector<uint32_t> storage(64);
        auto& dropped = ntb_t::create(as_buffer(storage), {256, 0}, 0);
        CHECK(append_filled(dropped, 0x11));
        CHECK(append_filled(dropped, 0x22));
        auto& ntb = ntb_t::create(as_buffer(storage), {256, 0}, 1);
        CHECK(ntb.empty());
        CHECK(append_filled(ntb, 0x33));
        const auto dgs = rx_roundtrip<BIT_SIZE>(ntb.seal());
        CHECK(dgs.size() == 1U);
        CHECK(dgs[0][0] == 0x33);
    };

    TEMPLATE_TEST_CASE("tx_ntb: independent NTBs in two buffers", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto [first, first_storage] = make_tx_ntb<BIT_SIZE>(256);
        auto [second, second_storage] = make_tx_ntb<BIT_SIZE>(256);
        CHECK(append_filled(first, 0x11));
        CHECK(append_filled(second, 0x22));
        // sealing one doesn't disturb the other, that is being written
        const auto dg = second.allocate_datagram(DG_SIZE);
        const auto sealed = first.seal();
        std::ranges::fill(dg, 0x33);
        second.commit_datagram(dg);
        CHECK((rx_roundtrip<BIT_SIZE>(sealed) ==
               std::vector<std::vector<uint8_t>>{std::vector<uint8_t>(DG_SIZE, 0x11)}));
        CHECK((rx_roundtrip<BIT_SIZE>(second.seal()) ==
               std::vector<std::vector<uint8_t>>{std::vector<uint8_t>(DG_SIZE, 0x22),
                                                 std::vector<uint8_t>(DG_SIZE, 0x33)}));
    };

    // Fills NTBs up to every limit, so the saved pointers and the final table overlap in every way:
    // NTB32 pointers are 8 bytes, but the datagrams are only aligned to 4.
    TEMPLATE_TEST_CASE("tx_ntb: filled up to any size limit, all datagrams are intact", ntb16,
                       ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using ntb_t = usb::cdc::ncm::tx_ntb<BIT_SIZE>;
        bool all_intact = true;
        for (size_t dg_size = DG_MIN; dg_size <= 24; ++dg_size)
        {
            for (typename ntb_t::size_type limit = 64; limit <= 512; ++limit)
            {
                std::vector<uint32_t> storage(128, 0xA5A5A5A5U);
                auto& tx = ntb_t::create(as_buffer(storage), {limit, 0}, 0x1234);
                std::vector<std::vector<uint8_t>> sent;
                while (true)
                {
                    // different sizes, to notice mixed up pointers
                    const std::vector<uint8_t> dg(dg_size + (sent.size() % 3),
                                                  static_cast<uint8_t>(sent.size()));
                    if (not tx.append_datagram(dg.begin(), dg.end()))
                    {
                        break;
                    }
                    sent.push_back(dg);
                }
                if (sent.empty())
                {
                    continue;
                }
                const auto ntb = tx.seal();
                all_intact = all_intact and (ntb.size() <= limit) and
                             (ntb_sequence<BIT_SIZE>(ntb) == 0x1234) and
                             (rx_roundtrip<BIT_SIZE>(ntb) == sent);
            }
        }
        CHECK(all_intact);
    };

    TEMPLATE_TEST_CASE("tx_ntb: an empty NTB is created again with other limits", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using ntb_t = usb::cdc::ncm::tx_ntb<BIT_SIZE>;
        std::array<uint8_t, 100> large{};
        std::vector<uint32_t> storage(64);
        auto& small = ntb_t::create(as_buffer(storage), {80, 0}, 7);
        CHECK(small.allocate_datagram(large.size()).empty());
        auto& ntb = ntb_t::create(as_buffer(storage), {256, 1}, small.sequence());
        CHECK(ntb.append_datagram(large.begin(), large.end()));
        CHECK(ntb.allocate_datagram(DG_MIN).empty());
        const auto sealed = ntb.seal();
        CHECK(ntb_sequence<BIT_SIZE>(sealed) == 7);
        CHECK(rx_roundtrip<BIT_SIZE>(sealed).size() == 1U);
    };

    // The table's length field is 16 bit wide in NTB32 too.
    TEST_CASE("tx_ntb: the datagram count is limited by the table's length")
    {
        constexpr size_t MAX_COUNT = (65535 - 24) / 8;
        auto [ntb, storage] = make_tx_ntb<32>(256 * 1024);
        size_t count = 0;
        const std::array<uint8_t, DG_MIN> dg{};
        while (ntb.append_datagram(dg.begin(), dg.end()))
        {
            ++count;
        }
        CHECK(count == MAX_COUNT);
        CHECK(rx_roundtrip<32>(ntb.seal()).size() == MAX_COUNT);
    };

    TEMPLATE_TEST_CASE("tx_ntb: more than 255 datagrams", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        constexpr size_t COUNT = 600;
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(32768);
        std::array<uint8_t, DG_MIN> dg{};
        for (size_t i = 0; i < COUNT; ++i)
        {
            dg[0] = static_cast<uint8_t>(i);
            dg[1] = static_cast<uint8_t>(i >> 8);
            CHECK(tx.append_datagram(dg.begin(), dg.end()));
        }
        const auto dgs = rx_roundtrip<BIT_SIZE>(tx.seal());
        CHECK(dgs.size() == COUNT);
        for (size_t i = 0; i < dgs.size(); ++i)
        {
            CHECK((dgs[i][0] | (dgs[i][1] << 8)) == static_cast<int>(i));
        }
    };

    TEMPLATE_TEST_CASE("ntb_input_limits: SET_NTB_INPUT_SIZE validation", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        using limits_t = usb::cdc::ncm::ntb_input_limits<BIT_SIZE>;
        const auto request = [](uint32_t size, std::optional<uint16_t> count = std::nullopt)
        {
            std::vector<uint8_t> msg;
            for (unsigned shift = 0; shift < 32; shift += 8)
            {
                msg.push_back(static_cast<uint8_t>(size >> shift));
            }
            if (count.has_value())
            {
                msg.insert(msg.end(),
                           {static_cast<uint8_t>(*count), static_cast<uint8_t>(*count >> 8), 0, 0});
            }
            return msg;
        };
        limits_t limits{2048, 0};
        CHECK(limits.set(request(1024), 2048));
        CHECK((limits == limits_t{1024, 0}));
        CHECK(limits.set(request(2048, 300), 2048));
        CHECK((limits == limits_t{2048, 300}));
        // the short form keeps the datagram limit
        CHECK(limits.set(request(512), 2048));
        CHECK((limits == limits_t{512, 300}));
        CHECK(limits.set(request(512, 0), 2048));
        CHECK((limits == limits_t{512, 0}));
        // refused: nothing changes
        CHECK(not limits.set(request(2049), 2048));
        CHECK(not limits.set(request(0x10200), 2048));
        CHECK(not limits.set(request(0), 2048));
        CHECK(not limits.set(request(24), 2048));
        auto truncated = request(1024);
        truncated.pop_back();
        CHECK(not limits.set(truncated, 2048));
        CHECK(not limits.set({}, 2048));
        CHECK((limits == limits_t{512, 0}));
    };

    TEST_CASE("ntb_layout: valid buffer sizes")
    {
        using layout16 = usb::cdc::ncm::ntb_layout<16>;
        CHECK(layout16::buffer_size_valid(2048));
        CHECK(layout16::buffer_size_valid(65532));
        CHECK(not layout16::buffer_size_valid(65536));
        CHECK(not layout16::buffer_size_valid(0));
        CHECK(not layout16::buffer_size_valid(40));
        CHECK(layout16::buffer_size_valid(44));
        CHECK(usb::cdc::ncm::ntb_layout<32>::buffer_size_valid(65536));
    };

    // =======================================================================
    // rx_ntb - consuming in place
    // =======================================================================

    TEMPLATE_TEST_CASE("rx_ntb: datagram() stays the same until advanced", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto [tx, storage] = make_tx_ntb<BIT_SIZE>(256);
        CHECK(append_filled(tx, 0x11));
        CHECK(append_filled(tx, 0x22));
        const auto size = tx.seal().size();
        const auto buffer = as_buffer(*storage).first(size);
        auto* rx = usb::cdc::ncm::rx_ntb<BIT_SIZE>::open(buffer);
        // in the place of the header
        CHECK(static_cast<void*>(rx) == buffer.data());
        const auto first = rx->datagram();
        CHECK(first.data() == rx->datagram().data());
        CHECK(first[0] == 0x11);
        CHECK(rx->next() == rx);
        CHECK(rx->datagram()[0] == 0x22);
        CHECK(rx->next() == nullptr);
        // the end changes nothing
        CHECK(rx->next() == nullptr);
        CHECK(rx->datagram()[0] == 0x22);
    };

    TEMPLATE_TEST_CASE("rx_ntb: invalid data isn't opened, nor changed", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto invalid = make_ntb_ndp_at_end<BIT_SIZE>();
        invalid[0] ^= 0xFF;
        const auto original = invalid;
        CHECK(usb::cdc::ncm::rx_ntb<BIT_SIZE>::open(invalid) == nullptr);
        CHECK(invalid == original);
        CHECK(usb::cdc::ncm::rx_ntb<BIT_SIZE>::open({}) == nullptr);
    };

    TEMPLATE_TEST_CASE("rx_ntb: an NTB can be opened only once", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        auto ntb = make_ntb_ndp_at_end<BIT_SIZE>();
        CHECK(usb::cdc::ncm::rx_ntb<BIT_SIZE>::open(ntb) != nullptr);
        CHECK(usb::cdc::ncm::rx_ntb<BIT_SIZE>::open(ntb) == nullptr);
    };

    TEMPLATE_TEST_CASE("rx_ntb: an invalid concatenated NTB ends the walk", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        const auto ntb = make_ntb_ndp_at_end<BIT_SIZE>();
        auto both = ntb;
        both.insert(both.end(), ntb.begin(), ntb.end());
        both[ntb.size()] ^= 0xFF;
        auto [rx, storage] = make_rx_ntb<BIT_SIZE>(both);
        CHECK(drain_rx(rx).size() == 1U);
    };

    // The block length needn't be aligned, so the next NTB may start at any address.
    TEMPLATE_TEST_CASE("rx_ntb: concatenated NTBs at unaligned offsets", ntb16, ntb32)
    {
        constexpr size_t BIT_SIZE = TestType::value;
        for (size_t padding = 0; padding < 4; ++padding)
        {
            std::vector<uint8_t> all;
            for (uint8_t i = 0; i < 3; ++i)
            {
                auto [tx, storage] = make_tx_ntb<BIT_SIZE>(256);
                CHECK(append_filled(tx, static_cast<uint8_t>(0x10 * (i + 1))));
                CHECK(append_filled(tx, static_cast<uint8_t>((0x10 * (i + 1)) + 1)));
                const auto sealed = tx.seal();
                std::vector<uint8_t> ntb(sealed.begin(), sealed.end());
                ntb.resize(ntb.size() + padding);
                write_le(&ntb[8], static_cast<ntb_traits<BIT_SIZE>::index_t>(ntb.size()));
                all.insert(all.end(), ntb.begin(), ntb.end());
            }
            const auto dgs = rx_roundtrip<BIT_SIZE>(all);
            CHECK(dgs.size() == 6U);
            for (size_t i = 0; i < dgs.size(); ++i)
            {
                CHECK(dgs[i] ==
                      std::vector<uint8_t>(DG_SIZE,
                                           static_cast<uint8_t>((0x10 * ((i / 2) + 1)) + (i % 2))));
            }
        }
    };
};
