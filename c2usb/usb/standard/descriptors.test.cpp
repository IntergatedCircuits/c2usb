// SPDX-License-Identifier: MPL-2.0
#include "usb/standard/descriptors.hpp"
#include <array>
#include <bit>
#include <cstdint>
#include <tuple>
#include "death_test.hpp"
#include "test_framework.hpp"
#include "usb/base.hpp"
#include "usb/endpoint.hpp"

namespace
{
using ep_desc = usb::standard::descriptor::endpoint;
using usb::endpoint::address;
using usb::endpoint::type;
namespace iso = usb::endpoint::isochronous;
using usb::standard::descriptor::make_endpoint_attributes;

using bytes = std::array<uint8_t, 7>;

/// @brief  The descriptor's bytes from its fields. A constant std::bit_cast isn't used,
///         because older Clang versions don't support it on bit-fields.
constexpr bytes field_bytes(const ep_desc& desc)
{
    const unsigned attributes = static_cast<unsigned>(desc.type()) |
                                (static_cast<unsigned>(desc.synchronization()) << 2U) |
                                (static_cast<unsigned>(desc.usage()) << 4U);
    return {desc.bLength,
            static_cast<uint8_t>(desc.bDescriptorType),
            desc.address(),
            static_cast<uint8_t>(attributes),
            static_cast<uint8_t>(desc.max_packet_size() & 0xFFU),
            static_cast<uint8_t>(desc.max_packet_size() >> 8U),
            desc.interval()};
}

// the defaults
constexpr auto iso_default =
    ep_desc::isochronous(address(0x81), 1023, iso::sync::ASYNCHRONOUS, iso::usage::DATA);
constexpr bytes iso_default_bytes{7, 5, 0x81, 0x05, 0xFF, 0x03, 1};
static_assert(field_bytes(iso_default) == iso_default_bytes);

constexpr auto iso_fs = ep_desc::isochronous(address(0x02), 192, iso::sync::ADAPTIVE,
                                             iso::usage::EXPLICIT_FEEDBACK_DATA, 1);
constexpr bytes iso_fs_bytes{7, 5, 0x02, 0x29, 0xC0, 0x00, 1};
static_assert(field_bytes(iso_fs) == iso_fs_bytes);

constexpr auto iso_hs =
    ep_desc::isochronous(address(0x83), 1024, iso::sync::SYNCHRONOUS, iso::usage::FEEDBACK, 4);
constexpr bytes iso_hs_bytes{7, 5, 0x83, 0x1D, 0x00, 0x04, 4};
static_assert(field_bytes(iso_hs) == iso_hs_bytes);

constexpr auto iso_hs_mult1 =
    ep_desc::isochronous(address(0x83), 513, iso::sync::ASYNCHRONOUS, iso::usage::DATA, 1, 1);
constexpr bytes iso_hs_mult1_bytes{7, 5, 0x83, 0x05, 0x01, 0x0A, 1};
static_assert(field_bytes(iso_hs_mult1) == iso_hs_mult1_bytes);

constexpr auto iso_hs_mult2 =
    ep_desc::isochronous(address(0x83), 1024, iso::sync::ASYNCHRONOUS, iso::usage::DATA, 16, 2);
constexpr bytes iso_hs_mult2_bytes{7, 5, 0x83, 0x05, 0x00, 0x14, 16};
static_assert(field_bytes(iso_hs_mult2) == iso_hs_mult2_bytes);

// mult bits passed in the packet size are kept
static_assert(field_bytes(ep_desc::isochronous(address(0x83), 1024 | (2U << 11U),
                                               iso::sync::ASYNCHRONOUS, iso::usage::DATA, 16)) ==
              iso_hs_mult2_bytes);

// no big-endian target is built, so this is what covers the specialization
constexpr auto big = make_endpoint_attributes<std::endian::big>(
    type::ISOCHRONOUS, iso::sync::ADAPTIVE, iso::usage::FEEDBACK);
static_assert(big.type == type::ISOCHRONOUS);
static_assert(big.iso_sync == iso::sync::ADAPTIVE);
static_assert(big.iso_usage == iso::usage::FEEDBACK);
static_assert(big.reserved == 0);
static_assert(sizeof(big) == 1);

/// @brief  Turns the byte of the 2-bit fields into what the opposite bit-field order gives.
constexpr uint8_t mirror_fields(uint8_t byte)
{
    return static_cast<uint8_t>(((byte & 0x03U) << 6U) | ((byte & 0x0CU) << 2U) |
                                ((byte & 0x30U) >> 2U) | ((byte & 0xC0U) >> 6U));
}

#ifndef NDEBUG
bool iso_aborts(uint16_t mps, uint8_t interval, uint8_t additional_transactions)
{
    return test::aborts(
        [&]
        {
            std::ignore = ep_desc::isochronous(address(0x81), mps, iso::sync::NONE,
                                               iso::usage::DATA, interval, additional_transactions);
        });
}
#endif
} // namespace

SUITE(usb_descriptors)
{
    TEST_CASE("isochronous endpoint descriptor memory")
    {
        CHECK(std::bit_cast<bytes>(iso_default) == iso_default_bytes);
        CHECK(std::bit_cast<bytes>(iso_fs) == iso_fs_bytes);
        CHECK(std::bit_cast<bytes>(iso_hs) == iso_hs_bytes);
        CHECK(std::bit_cast<bytes>(iso_hs_mult1) == iso_hs_mult1_bytes);
        CHECK(std::bit_cast<bytes>(iso_hs_mult2) == iso_hs_mult2_bytes);
    };

    TEST_CASE("endpoint attributes on both endiannesses")
    {
        // bit-fields are allocated from the LSB on little-endian hosts, from the MSB on big-endian
        constexpr auto foreign =
            std::endian::native == std::endian::little ? std::endian::big : std::endian::little;
        for (uint8_t raw = 0; raw < 0x30; raw++)
        {
            const auto t = static_cast<type>(raw & 3U);
            const auto s = static_cast<iso::sync>((raw >> 2U) & 3U);
            const auto u = static_cast<iso::usage>(raw >> 4U);
            CHECK(std::bit_cast<uint8_t>(make_endpoint_attributes(t, s, u)) == raw);
            CHECK(mirror_fields(
                      std::bit_cast<uint8_t>(make_endpoint_attributes<foreign>(t, s, u))) == raw);
        }
    };

    TEST_CASE("total payload limit")
    {
        using usb::speed;
        using usb::endpoint::total_payload_limit;
        CHECK(total_payload_limit(type::ISOCHRONOUS, speed::HIGH) == 3072);
        CHECK(total_payload_limit(type::INTERRUPT, speed::HIGH) == 3072);
        CHECK(total_payload_limit(type::ISOCHRONOUS, speed::FULL) == 1023);
        CHECK(total_payload_limit(type::INTERRUPT, speed::FULL) == 64);
        CHECK(total_payload_limit(type::BULK, speed::HIGH) == 512);
        CHECK(total_payload_limit(type::ISOCHRONOUS, speed::NONE) == 0);
#if C2USB_HAS_STATIC_CONSTEXPR
        static_assert(total_payload_limit(type::ISOCHRONOUS, speed::HIGH) ==
                      3 * usb::endpoint::packet_size_limit(type::ISOCHRONOUS, speed::HIGH));
#endif
    };

#ifndef NDEBUG
    TEST_CASE("isochronous endpoint descriptor limits")
    {
        CHECK(iso_aborts(1024, 0, 0));
        CHECK(not iso_aborts(1024, 16, 0));
        CHECK(iso_aborts(1024, 17, 0));
        CHECK(iso_aborts(1024, 1, 3));
        // USB 2.0 table 9-14
        CHECK(iso_aborts(512, 1, 1));
        CHECK(not iso_aborts(513, 1, 1));
        CHECK(iso_aborts(682, 1, 2));
        CHECK(not iso_aborts(683, 1, 2));
        CHECK(iso_aborts(1025, 1, 1));
        // mult bits both in the packet size and in the parameter
        CHECK(iso_aborts(1024 | (1U << 11U), 1, 1));
    };
#endif
};
