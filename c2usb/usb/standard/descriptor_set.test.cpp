// SPDX-License-Identifier: MPL-2.0
#include "usb/standard/descriptor_set.hpp"
#include "test_framework.hpp"

#include <array>

namespace
{
// BOS header (5 bytes) followed by two 5-byte device capability descriptors
constexpr std::array<uint8_t, 15> make_bos(uint8_t num_caps, uint8_t total_len = 15)
{
    return {5,        0x0F, total_len, 0, num_caps, //
            5,        0x10, 0x05,      1, 2,        //
            5,        0x10, 0x05,      3, 4};
}

// iterate with a safety cap, so a regression fails instead of hanging
size_t count_iterations(const usb::standard::bos_capability_set& set)
{
    size_t n = 0;
    for (auto it = set.begin(); it != set.end(); ++it)
    {
        if (++n > 100)
        {
            break;
        }
    }
    return n;
}
} // namespace

SUITE(usb_bos_capability_set)
{
    TEST_CASE("matching count iterates all capabilities")
    {
        const auto bos = make_bos(2);
        usb::standard::bos_capability_set set{std::span<const uint8_t>(bos)};
        CHECK(set.valid());
        CHECK(set.size() == 2);
        CHECK(count_iterations(set) == 2);
    };

    TEST_CASE("undercounted bNumDeviceCaps terminates and is invalid")
    {
        const auto bos = make_bos(1);
        usb::standard::bos_capability_set set{std::span<const uint8_t>(bos)};
        CHECK(count_iterations(set) == 1);
        CHECK(not set.valid());
    };

    TEST_CASE("overcounted bNumDeviceCaps terminates and is invalid")
    {
        const auto bos = make_bos(3);
        usb::standard::bos_capability_set set{std::span<const uint8_t>(bos)};
        CHECK(count_iterations(set) <= 3);
        CHECK(not set.valid());
    };

    TEST_CASE("zero capabilities with trailing data is invalid")
    {
        const auto bos = make_bos(0);
        usb::standard::bos_capability_set set{std::span<const uint8_t>(bos)};
        CHECK(count_iterations(set) == 0);
        CHECK(not set.valid());
    };

    TEST_CASE("wrong total length is rejected")
    {
        const auto bos = make_bos(2, 14);
        usb::standard::bos_capability_set set{std::span<const uint8_t>(bos)};
        CHECK(not set.valid());
    };
};
