// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cassert>
#include "usb/control.hpp"
#include "usb/endpoint.hpp"
#include "usb/version.hpp"
#include <bitfilled.hpp>
#include <string_view>

namespace usb
{
namespace standard::descriptor
{
struct device;
struct interface;
struct interface_association;
} // namespace standard::descriptor

struct class_info
{
    uint8_t class_code{};
    uint8_t subclass_code{};
    uint8_t protocol_code{};

    constexpr class_info() = default;
    template <typename TSubclass, typename TProtocol>
    constexpr class_info(uint8_t class_c, TSubclass subclass_c, TProtocol protocol_c)
        : class_code(class_c),
          subclass_code(static_cast<uint8_t>(subclass_c)),
          protocol_code(static_cast<uint8_t>(protocol_c))
    {}

    friend standard::descriptor::device* operator<<(standard::descriptor::device* desc,
                                                    const class_info& ci);
    friend standard::descriptor::interface* operator<<(standard::descriptor::interface* desc,
                                                       const class_info& ci);
    friend standard::descriptor::interface_association*
    operator<<(standard::descriptor::interface_association* desc, const class_info& ci);
};
} // namespace usb

namespace usb::standard::descriptor
{
enum class type : uint8_t
{
    DEVICE = 0x01,                    /// Device descriptor
    CONFIGURATION = 0x02,             /// Configuration descriptor
    STRING = 0x03,                    /// String descriptor
    INTERFACE = 0x04,                 /// Interface descriptor
    ENDPOINT = 0x05,                  /// Endpoint descriptor
    DEVICE_QUALIFIER = 0x06,          /// Device qualifier descriptor
    OTHER_SPEED_CONFIGURATION = 0x07, /// Device descriptor for other supported speed
    INTERFACE_POWER = 0x08,           /// Interface power descriptor
    ON_THE_GO = 0x09,                 /// On-the-go (OTG)
    OTG = ON_THE_GO,
    DEBUG_ = 0x0A,                ///
    INTERFACE_ASSOCIATION = 0x0B, /// Interface Association Descriptor
    BINARY_OBJECT_STORE = 0x0F,   /// Binary device Object Store descriptor
    BOS = BINARY_OBJECT_STORE,
    DEVICE_CAPABILITY = 0x10, /// Device capability descriptor (part of BOS)

    SUPERSPEED_USB_ENDPOINT_COMPANION = 0x30,
    SUPERSPEEDPLUS_ISOCHRONOUS_ENDPOINT_COMPANION = 0x31,
};

struct device : public usb::descriptor<device>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::DEVICE;

    version bcdUSB;            /// USB Specification Number which device complies to
    uint8_t bDeviceClass{};    /// Class Code (Assigned by USB Org)
                               /// If equal to Zero, each interface specifies its own class code
                               /// If equal to 0xFF, the class code is vendor specified.
                               /// Otherwise field is valid Class Code.
    uint8_t bDeviceSubClass{}; /// Subclass Code (Assigned by USB Org)
    uint8_t bDeviceProtocol{}; /// Protocol Code (Assigned by USB Org)
    uint8_t
        bMaxPacketSize{};  /// Maximum Packet Size for Zero Endpoint. Valid Sizes are 8, 16, 32, 64
    le_uint16_t idVendor;  /// Vendor ID (Assigned by USB Org)
    le_uint16_t idProduct; /// Product ID (Assigned by Manufacturer)
    version bcdDevice;     /// Device Release Number
    istring iManufacturer{};      /// Index of Manufacturer String Descriptor
    istring iProduct{};           /// Index of Product String Descriptor
    istring iSerialNumber{};      /// Index of Serial Number String Descriptor
    uint8_t bNumConfigurations{}; /// Number of Possible Configurations
};

struct configuration : public usb::descriptor<configuration>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::CONFIGURATION;

    le_uint16_t wTotalLength;      /// Total length in bytes of data returned
    uint8_t bNumInterfaces{};      /// Number of Interfaces
    uint8_t bConfigurationValue{}; /// Value to use as an argument to select this configuration
    istring iConfiguration{};      /// Index of String Descriptor describing this configuration
    struct attributes : bitfilled::host_integer<uint8_t>
    {
        BF_COPY_SUPERCLASS(attributes)
        BF_BITS(bool, 5) remote_wakeup;
        BF_BITS(bool, 6) self_powered;
    } bmAttributes{0x80};       /// 0b1[Self Powered][Remote Wakeup]00000
    uint8_t bMaxPower{100 / 2}; /// Maximum Power Consumption in 2mA units

    [[nodiscard]] constexpr uint16_t max_power_mA() const { return bMaxPower * 2; }
};

template <size_t SIZE>
struct language_id : public usb::descriptor<language_id<SIZE>>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::STRING;

    std::array<le_uint16_t, SIZE>
        wLANGID; /// Supported Language Codes (e.g. 0x0409 English - United States)

    template <typename... TArgs>
    constexpr explicit language_id(TArgs&&... args)
        : usb::descriptor<language_id<SIZE>>(),
          wLANGID{{static_cast<le_uint16_t>(std::forward<TArgs>(args))...}}
    {}
};

struct string : public usb::descriptor<string>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::STRING;

    // TODO: https://people.kernel.org/kees/bounded-flexible-arrays-in-c
    // NOLINTNEXTLINE(*-avoid-c-arrays)
    alignas(char16_t) le_uint16_t Data[0];

    constexpr string() = default;
    constexpr explicit string(uint8_t length)
        : usb::descriptor<string>(length)
    {}
    [[nodiscard]] std::enable_if_t<std::endian::native == std::endian::little, std::u16string_view>
    u16string() const
    {
        if (bLength <= sizeof(usb::descriptor_header))
        {
            return {};
        }
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-align"
        // NOLINTNEXTLINE(*-type-reinterpret-cast)
        return {reinterpret_cast<const char16_t*>(Data),
                (bLength - sizeof(usb::descriptor_header)) / sizeof(char16_t)};
#pragma GCC diagnostic pop
    }
};

struct interface : public usb::descriptor<interface>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::INTERFACE;

    uint8_t bInterfaceNumber{};   /// Number of Interface
    uint8_t bAlternateSetting{};  /// Value used to select alternative setting
    uint8_t bNumEndpoints{};      /// Number of Endpoints used for this interface
    uint8_t bInterfaceClass{};    /// Class Code (Assigned by USB Org)
    uint8_t bInterfaceSubClass{}; /// Subclass Code (Assigned by USB Org)
    uint8_t bInterfaceProtocol{}; /// Protocol Code (Assigned by USB Org)
    istring iInterface{};         /// Index of String Descriptor Describing this interface
};

template <std::endian E>
struct endpoint_attributes_impl;
template <>
struct endpoint_attributes_impl<std::endian::little>
{
    usb::endpoint::type type : 2 = {};
    usb::endpoint::isochronous::sync iso_sync : 2 = {};
    usb::endpoint::isochronous::usage iso_usage : 2 = {};
    uint8_t reserved : 2 = 0; // named, so that it's always zero
};
template <>
struct endpoint_attributes_impl<std::endian::big>
{
    uint8_t reserved : 2 = 0; // named, so that it's always zero
    usb::endpoint::isochronous::usage iso_usage : 2 = {};
    usb::endpoint::isochronous::sync iso_sync : 2 = {};
    usb::endpoint::type type : 2 = {};
};

/// @brief  Sets the fields by name, as the member order depends on the endianness.
template <std::endian E = std::endian::native>
[[nodiscard]] constexpr endpoint_attributes_impl<E>
make_endpoint_attributes(usb::endpoint::type type, usb::endpoint::isochronous::sync sync,
                         usb::endpoint::isochronous::usage usage)
{
    endpoint_attributes_impl<E> attributes{};
    attributes.type = type;
    attributes.iso_sync = sync;
    attributes.iso_usage = usage;
    return attributes;
}

struct endpoint : public usb::descriptor<endpoint>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::ENDPOINT;

    /// Endpoint Address 0b[0=Out / 1=In]000[Endpoint Number]
    usb::endpoint::address bEndpointAddress;

    using attributes = endpoint_attributes_impl<std::endian::native>;
    static_assert(sizeof(attributes) == 1);

    attributes bmAttributes{};

    /// Maximum Packet Size this endpoint is capable of sending or receiving
    le_uint16_t wMaxPacketSize;

    /// Interval for polling endpoint data transfers.
    /// Isochronous, and HS interrupt: 2^(bInterval-1) (micro)frames, 1 to 16.
    /// LS / FS interrupt: frame count, 1 to 255. HS bulk OUT: maximum NAK rate.
    uint8_t bInterval{};

    [[nodiscard]] constexpr usb::endpoint::address address() const { return bEndpointAddress; }

    [[nodiscard]] constexpr auto type() const { return bmAttributes.type; }
    [[nodiscard]] constexpr auto synchronization() const { return bmAttributes.iso_sync; }
    [[nodiscard]] constexpr auto usage() const { return bmAttributes.iso_usage; }
    [[nodiscard]] constexpr uint16_t max_packet_size() const { return wMaxPacketSize; }
    [[nodiscard]] constexpr uint8_t interval() const { return bInterval; }

    [[nodiscard]] constexpr static endpoint bulk(usb::endpoint::address addr, uint16_t mps,
                                                 uint8_t interval = 0)
    {
        return {addr, mps, usb::endpoint::type::BULK, interval};
    }
    [[nodiscard]] C2USB_STATIC_CONSTEXPR static endpoint
    bulk(usb::endpoint::address addr, usb::speed speed, bool may_nak = false)
    {
        return {addr, usb::endpoint::packet_size_limit(usb::endpoint::type::BULK, speed),
                usb::endpoint::type::BULK,
                uint8_t((speed == usb::speed::HIGH) and may_nak ? 1 : 0)};
    }

    [[nodiscard]] constexpr static endpoint interrupt(usb::endpoint::address addr, uint16_t mps,
                                                      uint8_t interval)
    {
        return {addr, mps, usb::endpoint::type::INTERRUPT, interval};
    }
    [[nodiscard]] C2USB_STATIC_CONSTEXPR static endpoint
    interrupt(usb::endpoint::address addr, usb::speed speed, uint8_t interval)
    {
        return {addr, usb::endpoint::packet_size_limit(usb::endpoint::type::INTERRUPT, speed),
                usb::endpoint::type::INTERRUPT, interval};
    }

    /// @param  interval: the service interval is 2^(interval-1) frames (FS) or microframes (HS),
    ///         1 to 16, see @ref usb::endpoint::interval::from_microframes
    /// @param  additional_transactions: 0 to 2 more packets per microframe, only for HS.
    ///         The packet size must be 513 to 1024 with 1, 683 to 1024 with 2 (USB 2.0 table 9-14).
    [[nodiscard]] constexpr static endpoint isochronous(usb::endpoint::address addr, uint16_t mps,
                                                        usb::endpoint::isochronous::sync sync,
                                                        usb::endpoint::isochronous::usage usage,
                                                        uint8_t interval = 1,
                                                        uint8_t additional_transactions = 0)
    {
        assert((1 <= interval) and (interval <= 16));
        assert(additional_transactions <= 2);
        // this also rejects an mps that already has mult bits
        assert((additional_transactions == 0) or
               ((mps >= (additional_transactions == 1 ? 513 : 683)) and (mps <= 1024)));
        return {
            addr,
            static_cast<uint16_t>(mps | (static_cast<unsigned>(additional_transactions) << 11U)),
            usb::endpoint::type::ISOCHRONOUS,
            interval,
            sync,
            usage};
    }

    /// @brief  Any type of data endpoint, from the raw values of the fields.
    constexpr endpoint(
        usb::endpoint::address addr, std::uint16_t mps, usb::endpoint::type t, uint8_t interval,
        usb::endpoint::isochronous::sync sync = usb::endpoint::isochronous::sync::NONE,
        usb::endpoint::isochronous::usage usage = usb::endpoint::isochronous::usage::DATA)
        : bEndpointAddress(addr),
          bmAttributes(make_endpoint_attributes(t, sync, usage)),
          wMaxPacketSize(mps),
          bInterval(interval)
    {}
};

struct device_qualifier : public usb::descriptor<device_qualifier>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::DEVICE_QUALIFIER;

    version bcdUSB;            /// USB Specification Number which device complies to
    uint8_t bDeviceClass{};    /// Class Code (Assigned by USB Org)
                               /// If equal to Zero, each interface specifies its own class code
                               /// If equal to 0xFF, the class code is vendor specified.
                               /// Otherwise field is valid Class Code.
    uint8_t bDeviceSubClass{}; /// Subclass Code (Assigned by USB Org)
    uint8_t bDeviceProtocol{}; /// Protocol Code (Assigned by USB Org)
    uint8_t
        bMaxPacketSize{}; /// Maximum Packet Size for Zero Endpoint. Valid Sizes are 8, 16, 32, 64
    uint8_t bNumConfigurations{}; /// Number of Possible Configurations
    uint8_t bReserved{};          /// Keep 0
};

struct binary_object_store : public usb::descriptor<binary_object_store>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::BINARY_OBJECT_STORE;

    le_uint16_t wTotalLength; /// Total length in bytes of data returned
    uint8_t bNumDeviceCaps{}; /// Number of device capabilities to follow
};

namespace device_capability
{
enum class type : uint8_t
{
    WIRELESS_USB = 0x01,      /// Defines the set of Wireless USB-specific device level capabilities
    USB_2p0_EXTENSION = 0x02, /// USB 2.0 Extension Descriptor
    SUPERSPEED_USB = 0x03, /// Defines the set of SuperSpeed USB specific device level capabilities
    CONTAINER_ID = 0x04, /// Defines the instance unique ID used to identify the instance across all
                         /// operating modes
    PLATFORM =
        0x05, /// Defines a device capability specific to a particular platform/operating system
    POWER_DELIVERY_CAPABILITY = 0x06, /// Defines the various PD Capabilities of this device
    BATTERY_INFO_CAPABILITY = 0x07, /// Provides information on each battery supported by the device
    PD_CONSUMER_PORT_CAPABILITY = 0x08, /// The consumer characteristics of a port on the device
    PD_PROVIDER_PORT_CAPABILITY = 0x09, /// The provider characteristics of a port on the device
    SUPERSPEED_PLUS =
        0x0A, /// Defines the set of SuperSpeed Plus USB specific device level capabilities
    PRECISION_TIME_MEASUREMENT = 0x0B, /// Precision Time Measurement (PTM) Capability Descriptor
    WIRELESS_USB_EXT =
        0x0C,         /// Defines the set of Wireless USB 1.1-specific device level capabilities
    BILLBOARD = 0x0D, /// Billboard capability
    AUTHENTICATION = 0x0E, /// Authentication Capability Descriptor
    BILLBOARD_EX = 0x0F,   /// Billboard Ex capability
    CONFIGURATION_SUMMARY =
        0x10, /// Summarizes configuration information for a function implemented by the device
    FW_STATUS_CAPABILITY = 0x11, /// Describes the capability to support FWStatus
};

template <class T>
struct descriptor : public usb::descriptor<T>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::DEVICE_CAPABILITY;

    constexpr static device_capability::type capability_type()
    {
        return static_cast<device_capability::type>(T::CAP_TYPE_CODE);
    }

    uint8_t bDevCapabilityType{static_cast<uint8_t>(capability_type())};
};

struct usb_2p0_extension : public device_capability::descriptor<usb_2p0_extension>
{
    constexpr static auto CAP_TYPE_CODE = device_capability::type::USB_2p0_EXTENSION;

    struct attributes : le_uint32_t
    {
        BF_COPY_SUPERCLASS(attributes)
        BF_BITS(bool, 1) link_power_mgmt;     /// Link Power Management support
        BF_BITS(bool, 2) besl_alt_hird;       /// BESL and alternate HIRD definitions support
        BF_BITS(bool, 3) baseline_besl_valid; /// Recommended Baseline BESL valid
        BF_BITS(bool, 4) deep_besl_valid;     /// Recommended Deep BESL valid
        BF_BITS(uint32_t, 8, 11) baseline_besl_value; /// Recommended Baseline BESL value
        BF_BITS(uint32_t, 12, 15) deep_besl_value;    /// Recommended Deep BESL value
    } bmAttributes{};
};

template <class T>
struct platform : public device_capability::descriptor<platform<T>>
{
    constexpr static auto CAP_TYPE_CODE = device_capability::type::PLATFORM;

    uint8_t bReserved{};
    uuid PlatformCapabilityUUID{};
    T CapabilityData{};
};

template <size_t CONFIGS_SIZE>
struct configuration_summary
    : public device_capability::descriptor<configuration_summary<CONFIGS_SIZE>>
{
    constexpr static auto CAP_TYPE_CODE = device_capability::type::CONFIGURATION_SUMMARY;

    const version bcdVersion{1, 0};
    uint8_t bClass{};
    uint8_t bSubClass{};
    uint8_t bProtocol{};
    const uint8_t bConfigurationCount{CONFIGS_SIZE};
    std::array<uint8_t, CONFIGS_SIZE> bConfigurationIndex{};
};
} // namespace device_capability

struct interface_association : public usb::descriptor<interface_association>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::INTERFACE_ASSOCIATION;

    uint8_t bFirstInterface{};   /// First associated interface
    uint8_t bInterfaceCount{};   /// Number of contiguous associated interfaces
    uint8_t bFunctionClass{};    /// Class Code (Assigned by USB Org)
    uint8_t bFunctionSubClass{}; /// Subclass Code (Assigned by USB Org)
    uint8_t bFunctionProtocol{}; /// Protocol Code (Assigned by USB Org)
    istring iFunction{};         /// Index of String Descriptor Describing this function

    constexpr static usb::class_info default_codes()
    {
        return {
            0xEF, /// Miscellaneous Device Class
            0x02, /// Common Class
            0x01  /// Interface Association Descriptor
        };
    }
};

struct otg : public usb::descriptor<otg>
{
    constexpr static auto TYPE_CODE = standard::descriptor::type::OTG;

    uint8_t bmAttributes{}; /// D7...4: Reserved (reset to zero)
                            /// D3: RSP support
                            /// D2: ADP support
                            /// D1: HNP support
                            /// D0: SRP support
    version bcdOTG;         /// The release of the OTG and EH supplement
};
} // namespace usb::standard::descriptor
