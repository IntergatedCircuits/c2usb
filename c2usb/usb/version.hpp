// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "usb/base.hpp"

namespace usb
{
/// @brief  Binary coded decimal (BCD) version format
class version : public le_uint16_t
{
  public:
    constexpr version() = default;
    constexpr version(uint8_t majo, uint8_t mino)
    {
        major() = majo;
        minor() = mino;
    }
    constexpr version(uint8_t majo, uint8_t mino, uint8_t subminor)
    {
        major() = majo;
        minor() = (static_cast<unsigned>(mino) << 4) | (subminor & 0xFU);
    }
    [[nodiscard]] constexpr uint8_t major() const { return storage[1]; }
    [[nodiscard]] constexpr uint8_t minor() const { return storage[0]; }
    [[nodiscard]] constexpr uint8_t& major() { return storage[1]; }
    [[nodiscard]] constexpr uint8_t& minor() { return storage[0]; }

    /// @brief Constructs the version from an inline string, which can contain [0;2] '.' characters.
    /// @param vstr: the version string to convert
    // NOLINTNEXTLINE(*-explicit-constructor)
    consteval version(const char* vstr)
        : version()
    {
        const auto* dpoint = decpoint(vstr);
        major() = str2bcd(vstr, dpoint);
        if (*dpoint == '\0')
        {
            return;
        }
        dpoint++;
        const auto* dpoint2 = decpoint(dpoint);
        minor() = str2bcd(dpoint, dpoint2);
        if (*dpoint2 == '\0')
        {
            return;
        }
        dpoint2++;
        minor() =
            (static_cast<unsigned>(minor()) << 4) | (0xFU & str2bcd(dpoint2, decpoint(dpoint2)));
    }

  private:
    constexpr static const char* decpoint(const char* str)
    {
        const auto* dpoint = str;
        for (; (*dpoint != '.') and (*dpoint != '\0'); ++dpoint)
        {
        }
        return dpoint;
    }
    constexpr static uint8_t str2bcd(const char* begin, const char* end)
    {
        uint8_t result = 0;
        for (int decimals = 0; decimals < (end - begin); ++decimals)
        {
            auto dchar = *(end - 1 - decimals);
            if ((dchar < '0') or ('9' < dchar))
            {
                return 0;
            }
            result |= static_cast<unsigned>(dchar - '0') << (4U * static_cast<unsigned>(decimals));
        }
        return result;
    }
};
} // namespace usb
