// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <bitfilled/integer.hpp>
#include <system_error>
#include <type_traits>

#if __has_include("autoconf.h")
#include "autoconf.h"
#elif __has_include("mcux_config.h")
#include "mcux_config.h"
#endif

#ifndef C2USB_UNUSED
#define C2USB_UNUSED(A) (void)sizeof(A)
#endif

/// @brief  Declares an object that USB transfers read or write, with the alignment that they need.
///         With a data cache the object mustn't share a cache line with anything else, as the USB
///         port cleans or invalidates whole lines for the DMA. This aligns the start only, the size
///         of the object has to be a multiple of the line as well. For objects that aren't, use
///         @ref c2usb::usb_transfer_buffer.
///         Zephyr configures the line size; on other platforms with a data cache that covers the
///         USB buffers, define this macro accordingly.
///         With `CONFIG_UDC_BUF_FORCE_NOCACHE` the buffers are in non-cached memory, so there is
///         no line to share, and the alignment is the same as Zephyr's `UDC_BUF_ALIGN`.
#ifndef C2USB_USB_TRANSFER_ALIGN
#if defined(CONFIG_DCACHE) && !defined(CONFIG_UDC_BUF_FORCE_NOCACHE)
#define C2USB_USB_TRANSFER_ALIGN(TYPE, ID)                                                         \
    alignas(std::uintptr_t) alignas(CONFIG_DCACHE_LINE_SIZE) TYPE ID
#else
#define C2USB_USB_TRANSFER_ALIGN(TYPE, ID) alignas(std::uintptr_t) TYPE ID
#endif
#endif

#define C2USB_HAS_STATIC_CONSTEXPR (__cpp_constexpr >= 202211L)
#if C2USB_HAS_STATIC_CONSTEXPR
#define C2USB_STATIC_CONSTEXPR constexpr
#else
#define C2USB_STATIC_CONSTEXPR
#endif

namespace c2usb
{
using std::nullptr_t;

using std::size_t;

using std::int16_t;
using std::int32_t;
using std::int64_t;
using std::int8_t;
using std::uint16_t;
using std::uint32_t;
using std::uint64_t;
using std::uint8_t;
template <std::size_t BIT_SIZE>
using le_uint_t = bitfilled::packed_integer<std::endian::little, BIT_SIZE / 8>;
using le_uint8_t = std::uint8_t;
using le_uint16_t = le_uint_t<16>;
using le_uint32_t = le_uint_t<32>;
using le_uint64_t = le_uint_t<64>;
using le_int8_t = std::int8_t;
using le_int16_t = bitfilled::packed_integer<std::endian::little, 2, std::int16_t>;
using le_int32_t = bitfilled::packed_integer<std::endian::little, 4, std::int32_t>;
using le_int64_t = bitfilled::packed_integer<std::endian::little, 8, std::int64_t>;
template <std::size_t BIT_SIZE>
using be_uint_t = bitfilled::packed_integer<std::endian::big, BIT_SIZE / 8>;
using be_uint8_t = std::uint8_t;
using be_uint16_t = be_uint_t<16>;
using be_uint32_t = be_uint_t<32>;
using be_uint64_t = be_uint_t<64>;
using be_int8_t = std::int8_t;
using be_int16_t = bitfilled::packed_integer<std::endian::big, 2, std::int16_t>;
using be_int32_t = bitfilled::packed_integer<std::endian::big, 4, std::int32_t>;
using be_int64_t = bitfilled::packed_integer<std::endian::big, 8, std::int64_t>;

template <std::size_t SIZE>
class reserved_t
{
  public:
    constexpr reserved_t() = default;

  private:
    using value_type = std::array<uint8_t, SIZE>;
    value_type data_{};
};
template <>
class reserved_t<0>
{
  public:
    constexpr reserved_t() = default;
};

/// @brief  The result class is a convenience wrapper for standard error codes,
///         storing the negative error code as an integer.
class result
{
    int code_;

  public:
    using enum std::errc;
    // NOLINTNEXTLINE(*-explicit-constructor)
    constexpr result(std::errc err)
        : code_(-static_cast<int>(err))
    {}
    constexpr explicit result(int err)
        : code_(err)
    {}
    /// @brief  Returns the stored error code as a raw negative POSIX error code.
    /// @return 0 if the result is OK, or a negative POSIX error code otherwise.
    [[nodiscard]] constexpr int to_int() const { return code_; }

    [[nodiscard]] constexpr bool success() const { return code_ == 0; }

    // NOLINTNEXTLINE(readability-identifier-naming): lower case, as std::errc values
    static constexpr std::errc ok = static_cast<std::errc>(0);
    static constexpr std::errc INVALID = static_cast<std::errc>(EINVAL);
    static constexpr std::errc NO_TRANSPORT = static_cast<std::errc>(ENODEV);
    static constexpr std::errc BUSY = static_cast<std::errc>(EBUSY);
    static constexpr std::errc NO_CONNECTION = static_cast<std::errc>(ENOTCONN);
    static constexpr std::errc NO_MEMORY = static_cast<std::errc>(ENOMEM);

    constexpr bool operator==(const result& other) const = default;
};

/// @brief  The interface base class is used by interface subclasses,
///         that contain only abstract virtual functions, and no member data.
///         This library limits multiple inheritance to interface subclasses.
///
///         Objects are never deleted, so that no vtable carries a deleting destructor, which
///         links `operator delete` and `free` into the image. The deleted `operator delete` is
///         inherited by every subclass: `delete`, and declaring a virtual destructor anywhere
///         below, are compile errors. A subclass that needs either declares its own
///         `operator delete`, which only covers itself and its subclasses. Without a virtual
///         destructor, make concrete classes `final`, so that they can be destroyed where they
///         are stored (e.g. in a `std::optional`). The same applies to @ref polymorphic.
// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions)
class interface
{
  public:
    constexpr interface() = default;
    static void operator delete(void*) = delete;
    static void operator delete[](void*) = delete;

    interface(const interface&) = delete;
    interface& operator=(const interface&) = delete;
    interface(interface&&) = delete;
    interface& operator=(interface&&) = delete;
};

/// @brief  The polymorphic base class is used by any subclass that implements polymorphism,
///         but isn't a pure interface class.
// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions)
class polymorphic
{
  public:
    constexpr polymorphic() = default;
    static void operator delete(void*) = delete;
    static void operator delete[](void*) = delete;

    polymorphic(const polymorphic&) = delete;
    polymorphic& operator=(const polymorphic&) = delete;
    polymorphic(polymorphic&&) = delete;
    polymorphic& operator=(polymorphic&&) = delete;
};

template <typename Type, std::size_t... SIZES>
constexpr auto join(const std::array<Type, SIZES>&... arrays)
{
    // https://stackoverflow.com/a/42774523
    std::array<Type, (SIZES + ...)> result;
    std::size_t index{};
    ((std::copy_n(arrays.begin(), SIZES, result.begin() + index), index += SIZES), ...);
    return result;
}

namespace detail
{
struct usb_transfer_aligned
{
    C2USB_USB_TRANSFER_ALIGN(uint8_t, data) {};
};
} // namespace detail

/// @brief  The alignment that @ref C2USB_USB_TRANSFER_ALIGN() gives, in bytes.
inline constexpr size_t USB_TRANSFER_ALIGNMENT = alignof(detail::usb_transfer_aligned);

/// @brief  Holds a small object that USB transfers read or write, such as a HID report, aligned and
///         padded to @ref USB_TRANSFER_ALIGNMENT, so nothing else shares its cache lines.
///         The size of a transfer is the object's: `sizeof(*buffer)`, not `sizeof(buffer)`, which
///         includes the padding.
/// @tparam T: the type of the object
template <typename T>
class usb_transfer_buffer
{
  public:
    using value_type = T;

    [[nodiscard]] constexpr T& operator*() { return value_; }
    [[nodiscard]] constexpr const T& operator*() const { return value_; }
    [[nodiscard]] constexpr T* operator->() { return &value_; }
    [[nodiscard]] constexpr const T* operator->() const { return &value_; }

  private:
    C2USB_USB_TRANSFER_ALIGN(T, value_) {};
};
static_assert((sizeof(usb_transfer_buffer<uint8_t>) == USB_TRANSFER_ALIGNMENT) and
              (alignof(usb_transfer_buffer<uint8_t>) == USB_TRANSFER_ALIGNMENT));

template <typename T>
constexpr unsigned aligned_size(size_t size)
{
    return (size + sizeof(T) - 1) & ~(sizeof(T) - 1);
}

template <typename T>
concept RawMemoryStorage =
    std::is_integral_v<T> and not std::is_same_v<T, bool>; // TODO: add std::byte?

template <typename T>
concept StdLayoutType = (std::is_standard_layout_v<T> and std::is_trivially_copyable_v<T> and
                         not std::is_polymorphic_v<T> and std::is_class_v<T>) or
                        std::is_enum_v<T>;

template <typename To, RawMemoryStorage From>
    requires StdLayoutType<std::remove_pointer_t<To>> and RawMemoryStorage<From> and
             (alignof(std::remove_pointer_t<To>) <= alignof(From)) and
             (not std::is_const_v<From> or std::is_const_v<std::remove_pointer_t<To>>)
[[nodiscard]] To std_layout_cast(From* ptr) noexcept
{
    // NOLINTNEXTLINE(*-type-reinterpret-cast)
    return reinterpret_cast<To>(ptr);
}

template <typename To, StdLayoutType From>
    requires StdLayoutType<From> and RawMemoryStorage<std::remove_pointer_t<To>> and
             (alignof(std::remove_pointer_t<To>) <= alignof(From)) and
             (not std::is_const_v<From> or std::is_const_v<std::remove_pointer_t<To>>)
[[nodiscard]] To std_layout_cast(From* ptr) noexcept
{
    // NOLINTNEXTLINE(*-type-reinterpret-cast)
    return reinterpret_cast<To>(ptr);
}

template <typename To, RawMemoryStorage From>
    requires RawMemoryStorage<From> and RawMemoryStorage<std::remove_pointer_t<To>> and
             (alignof(std::remove_pointer_t<To>) <= alignof(From)) and
             (not std::is_const_v<From> or std::is_const_v<std::remove_pointer_t<To>>)
[[nodiscard]] To std_layout_cast(From* ptr) noexcept
{
    // NOLINTNEXTLINE(*-type-reinterpret-cast)
    return reinterpret_cast<To>(ptr);
}

template <typename E>
[[nodiscard]] constexpr bool enum_contains(E value, E flag)
    requires(std::is_enum_v<E>)
{
    using ul_type = std::underlying_type_t<E>;
    return (static_cast<ul_type>(value) & static_cast<ul_type>(flag)) == static_cast<ul_type>(flag);
}

} // namespace c2usb
