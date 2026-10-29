// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <chrono>
#include "c2usb.hpp"
#if __has_include("zephyr/bluetooth/bluetooth.h")
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#else
#error "Unsupported platform"
#endif

namespace bluetooth
{
using namespace c2usb;

enum struct security : uint8_t
{
    L1_NONE = BT_SECURITY_L1,
    L2_UNAUTH_ENC = BT_SECURITY_L2, // Encryption with unauthenticated pairing
    L3_AUTH_ENC = BT_SECURITY_L3,   // Authenticated pairing with encryption
    L4_LE_SC = BT_SECURITY_L4,      // Authenticated LE Secure Connections pairing with encryption
};

/// @brief Creates a string out of a Bluetooth LE address.
struct le_address_str : public std::array<char, BT_ADDR_LE_STR_LEN>
{
    explicit le_address_str(const ::bt_conn* conn)
        : std::array<char, BT_ADDR_LE_STR_LEN>{}
    {
        bt_addr_le_to_str(bt_conn_get_dst(conn), data(), size());
    }
};

// aka scan window, 0.625 ms per count
template <typename T = uint16_t>
using baseband_slot = std::chrono::duration<T, std::ratio<625, 1'000'000>>;

// 1.25 ms per count
template <typename T = uint16_t>
using connection_interval = std::chrono::duration<T, std::ratio<1250, 1'000'000>>;

} // namespace bluetooth
