// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "i2c/base.hpp"
#include "usb/product_info.hpp"
#include <hid/report_protocol.hpp>

namespace i2c::hid
{
using usb::product_info;
using usb::version;

constexpr version SPEC_VERSION{"1.0"};

constexpr inline size_t REPORT_LENGTH_SIZE = sizeof(uint16_t);

/// @brief  The I2C HID descriptor is the first exchanged information,
///         describing the dynamic settings of the communication protocol.
struct descriptor
{
    le_uint16_t wHIDDescLength = sizeof(descriptor);
    version bcdVersion = SPEC_VERSION;
    le_uint16_t wReportDescLength;
    le_uint16_t wReportDescRegister;
    le_uint16_t wInputRegister;
    le_uint16_t wMaxInputLength;
    le_uint16_t wOutputRegister;
    le_uint16_t wMaxOutputLength;
    le_uint16_t wCommandRegister;
    le_uint16_t wDataRegister;
    le_uint16_t wVendorID;
    le_uint16_t wProductID;
    le_uint16_t wVersionID;
    reserved_t<4> reserved;

    constexpr descriptor() = default;

    constexpr descriptor& reset()
    {
        *this = descriptor();
        return *this;
    }

    constexpr descriptor& set_protocol(const ::hid::report_protocol& rp)
    {
        wReportDescLength = rp.descriptor.size();
        wMaxInputLength = REPORT_LENGTH_SIZE + rp.max_input_size;
        wMaxOutputLength = REPORT_LENGTH_SIZE + rp.max_output_size;
        return *this;
    }

    constexpr descriptor& set_product_info(const hid::product_info& pinfo)
    {
        wVendorID = pinfo.vendor_id;
        wProductID = pinfo.product_id;
        wVersionID = pinfo.product_version;
        return *this;
    }

    template <typename T>
    constexpr descriptor& set_registers()
    {
        wReportDescRegister = static_cast<uint16_t>(T::REPORT_DESCRIPTOR);
        wInputRegister = static_cast<uint16_t>(T::INPUT_REPORT);
        wOutputRegister = static_cast<uint16_t>(T::OUTPUT_REPORT);
        wCommandRegister = static_cast<uint16_t>(T::COMMAND);
        wDataRegister = static_cast<uint16_t>(T::DATA);
        return *this;
    }
};

/// @brief  I2C HID command set
enum class opcode : uint8_t
{
    // Mandatory
    RESET = 0x1,      /// Reset the device at any time
    GET_REPORT = 0x2, /// Request from HOST to DEVICE to retrieve a report (input/feature)
    SET_REPORT = 0x3, /// Request from HOST to DEVICE to set a report (output/feature)
    SET_POWER = 0x8,  /// Request from HOST to DEVICE to indicate preferred power setting

    // Optional
    GET_IDLE = 0x4, /// Request from HOST to DEVICE to retrieve the current idle rate for a report
    SET_IDLE = 0x5, /// Request from HOST to DEVICE to set the current idle rate for a report
    GET_PROTOCOL = 0x6, /// Request from HOST to DEVICE to retrieve the protocol mode
    SET_PROTOCOL = 0x7, /// Request from HOST to DEVICE to set the protocol mode
};

/// @brief  Commands with a report ID at or above this value use the extended (3 byte) format.
constexpr inline uint8_t SHORT_REPORT_ID_LIMIT = 0xf;

/// @brief  Storage class of commands, in the short (2 byte) or extended (3 byte) format.
///         All the data is held in this class (and none in derived classes),
///         to keep the commands standard layout types, for safe raw memory casting.
template <std::size_t SIZE>
class basic_command
{
    static_assert((SIZE == 2) or (SIZE == 3));

  public:
    constexpr static uint8_t SHORT_REPORT_ID_LIMIT = hid::SHORT_REPORT_ID_LIMIT;
    [[nodiscard]] constexpr hid::opcode opcode() const
    {
        return static_cast<hid::opcode>(buffer_[1]);
    }
    [[nodiscard]] constexpr bool is_extended() const
    {
        return (opcode() >= hid::opcode::GET_REPORT) and (opcode() <= hid::opcode::SET_IDLE) and
               ((buffer_[0] & SHORT_REPORT_ID_LIMIT) == SHORT_REPORT_ID_LIMIT);
    }
    [[nodiscard]] constexpr size_t size() const { return is_extended() ? 3 : 2; }
    [[nodiscard]] constexpr ::hid::report::type report_type() const
    {
        return static_cast<::hid::report::type>((static_cast<unsigned>(buffer_[0]) >> 4) & 0x3);
    }
    /// @note   When viewing received data in the extended format through a command_view,
    ///         the report ID is read from the byte following the 2 byte storage.
    [[nodiscard]] ::hid::report::id::type report_id() const
    {
        return is_extended() ? *(buffer_.data() + 2) : (buffer_[0] & SHORT_REPORT_ID_LIMIT);
    }
    [[nodiscard]] ::hid::report::selector report_selector() const
    {
        return {this->report_type(), this->report_id()};
    }
    [[nodiscard]] constexpr bool sleep() const { return (buffer_[0] & 1) != 0; }

  protected:
    constexpr basic_command(hid::opcode opcode, uint8_t value)
        : buffer_{value, static_cast<uint8_t>(opcode)}
    {}
    constexpr void set_extended_report_id(::hid::report::id::type report_id)
        requires(SIZE == 3)
    {
        buffer_[2] = report_id;
    }

  private:
    std::array<uint8_t, SIZE> buffer_{};
};

/// @brief  Storage class for viewing received commands of either format.
using command_view = basic_command<2>;

/// @brief  Storage class for creating commands.
template <::hid::report::id::type REPORT_ID = 0>
class command : public basic_command<(REPORT_ID >= SHORT_REPORT_ID_LIMIT) ? 3 : 2>
{
    constexpr static bool extended() { return REPORT_ID >= SHORT_REPORT_ID_LIMIT; }
    using base = basic_command<extended() ? 3 : 2>;

  public:
    constexpr explicit command(hid::opcode opcode, bool sleep = false)
        : base(opcode, sleep)
    {}
    constexpr command(hid::opcode opcode, ::hid::report::type type)
        : base(opcode, (static_cast<unsigned>(type) << 4) |
                           std::min<uint8_t>(REPORT_ID, SHORT_REPORT_ID_LIMIT))
    {
        if constexpr (extended())
        {
            this->set_extended_report_id(REPORT_ID);
        }
    }
};
static_assert(std::is_standard_layout_v<command<>> and std::is_trivially_copyable_v<command<>>);
static_assert(std::is_standard_layout_v<command<SHORT_REPORT_ID_LIMIT>> and
              std::is_trivially_copyable_v<command<SHORT_REPORT_ID_LIMIT>>);
static_assert((sizeof(command<>) == 2) and (sizeof(command<SHORT_REPORT_ID_LIMIT>) == 3));

/// @brief  Storage for most common command data size.
struct short_data
{
    le_uint16_t length{sizeof(short_data)};
    le_uint16_t value;

    [[nodiscard]] constexpr bool valid_size() const
    {
        return length == static_cast<uint16_t>(sizeof(*this));
    }
};
} // namespace i2c::hid
