// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "c2usb.hpp"

namespace i2c
{
using namespace c2usb;

enum class direction : uint8_t
{
    WRITE = 0, /// The master sends data to the receiver slave
    READ = 1,  /// The master receives data from the sender slave
};

/// @brief  I2C slave address type
class address
{
  public:
    enum class mode : uint16_t
    {
        _7BIT = 0,
        _10BIT = 0x7800,
    };

    constexpr explicit address(uint16_t code, mode m = mode::_7BIT)
        : code_(static_cast<uint16_t>(code & code_mask(m)) | static_cast<uint16_t>(m))
    {}
    [[nodiscard]] bool is_10bit() const
    {
        return (code_ & MODE_MASK) == static_cast<uint16_t>(mode::_10BIT);
    }
    [[nodiscard]] uint16_t raw() const { return code_; }

    constexpr bool operator==(const address& rhs) const = default;

    // special reserved addresses
    constexpr static auto general_call() { return address(0); }
    constexpr static auto start_byte() { return address(1); }
    constexpr static auto cbus() { return address(2); }

  private:
    static constexpr uint16_t code_mask(mode m) { return m == mode::_7BIT ? 0x7f : 0x3ff; }
    static constexpr uint16_t MODE_MASK = 0x7c00;
    const uint16_t code_;
};

} // namespace i2c
