// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <bit>
#include <cassert>
#include "reference_array_view.hpp"
#include "usb/standard/descriptors.hpp"
#include <type_traits>

namespace usb::df
{
class function;
namespace stream
{
class base;
}
} // namespace usb::df

namespace usb::df::config
{

/// @brief  A boolean wrapper for explicitly typed remote wakeup configuration.
struct remote_wakeup_tag
{
    constexpr explicit remote_wakeup_tag(bool enabled = false)
        : enabled_(enabled)
    {}
    // NOLINTNEXTLINE(*-explicit-constructor)
    constexpr operator bool() const { return enabled_; }

  private:
    bool enabled_;
} constexpr inline remote_wakeup{true}; // NOLINT(readability-identifier-naming): reads as a flag

/// @brief  Contains all power-related configuration data.
class power
{
  public:
    using source = usb::power::source;

    [[nodiscard]] constexpr static auto bus(uint16_t max_current_mA = 100,
                                            remote_wakeup_tag remote_wake = remote_wakeup_tag())
    {
        return power(source::BUS, max_current_mA, remote_wake);
    }
    [[nodiscard]] constexpr static auto self(remote_wakeup_tag remote_wake = remote_wakeup_tag())
    {
        return power(source::DEVICE, 0, remote_wake);
    }
    [[nodiscard]] constexpr static auto shared(uint16_t max_current_mA,
                                               remote_wakeup_tag remote_wake = remote_wakeup_tag())
    {
        return power(source::DEVICE, max_current_mA, remote_wake);
    }

    [[nodiscard]] constexpr auto power_source() const
    {
        return static_cast<usb::power::source>((static_cast<unsigned>(value_) >> 6) & 1);
    }
    [[nodiscard]] constexpr bool self_powered() const { return static_cast<bool>(power_source()); }
    [[nodiscard]] constexpr auto remote_wakeup() const
    {
        return static_cast<bool>((static_cast<unsigned>(value_) >> 5) & 1);
    }
    [[nodiscard]] constexpr unsigned max_power_mA() const { return value_ >> 7; }
    [[nodiscard]] constexpr bool valid() const { return value_ != 0; }

    // functions for populating the configuration descriptor
    [[nodiscard]] constexpr uint8_t desc_max_power() const { return value_ >> 8; }
    [[nodiscard]] constexpr uint8_t desc_attributes() const { return 0x80 | value_; }

  protected:
    constexpr explicit power(source src = source::BUS, uint16_t max_current_mA = 100,
                             remote_wakeup_tag remote_wake = remote_wakeup_tag())
        : value_((static_cast<unsigned>(bool(remote_wake)) << 5) |
                 (static_cast<unsigned>(src) << 6) | (static_cast<unsigned>(max_current_mA) << 7))
    {}

  private:
    uint16_t value_{};
};

static_assert((sizeof(std::uintptr_t) == 4) or (sizeof(std::uintptr_t) == 8));

/// @brief  Stores the global information of a configuration.
class alignas(std::uintptr_t) header : public power
{
  public:
    /// @brief  Constructs the header for a configuration.
    /// @param  p: the power settings for the given configuration
    /// @param  name: an optional name that will be used as the iConfiguration string descriptor
    constexpr explicit header(const power& p, const char_t* name = {})
        : power(p), name_(name)
    {}
    [[nodiscard]] constexpr const char_t* name() const { return name_; }
    [[nodiscard]] constexpr uint8_t config_size() const { return config_size_; }

    header(header&&) = delete;
    header& operator=(header&&) = delete;
    ~header() = default;

  private:
    friend struct detail;
    template <class Allocator>
    friend class builder;

    constexpr void set_size(uint8_t size) { config_size_ = size; }
    constexpr header(const header&) = default;
    constexpr header& operator=(const header&) = default;

    uint8_t config_size_{};
    [[maybe_unused]] std::array<uint8_t, sizeof(std::uintptr_t) - 3> reserved_{};
    const char_t* name_{};
};

class interface_endpoint_view;

/// @brief Stores information of an interface in a configuration.
class alignas(std::uintptr_t) interface
{
  public:
    /// @brief  Construct an interface config element.
    /// @param  func: reference to the associated function
    /// @param  function_index: relative index of this interface in the function's interface set
    /// @param  alt_settings: the number of alternate settings supported by this interface
    /// @param  sof_notify: whether the function requires start-of-frame notifications
    constexpr explicit interface(df::function& func, uint8_t function_index = 0,
                                 uint8_t alt_settings = 0, bool sof_notify = false)
        : alt_settings_(alt_settings), function_index_(function_index), function_(&func)
    {
        // only first byte is guaranteed to exist on all platforms
        reserved_[0] = uint8_t(sof_notify);
    }
    [[nodiscard]] constexpr bool valid() const
    {
        return (always_zero_ == 0) and (function_ != nullptr);
    }
    [[nodiscard]] constexpr df::function& function() const { return *function_; }
    [[nodiscard]] constexpr uint8_t function_index() const { return function_index_; }
    [[nodiscard]] constexpr bool primary() const { return function_index() == 0; }
    [[nodiscard]] constexpr uint8_t alt_setting_count() const { return alt_settings_ + 1; }
    [[nodiscard]] constexpr bool sof_notify() const { return reserved_[0] != 0; }
    // only works if the interface is used through the make_config() created object
    [[nodiscard]] interface_endpoint_view endpoints() const;

    interface(const interface&) = delete;
    interface& operator=(const interface&) = delete;
    interface(interface&&) = delete;
    interface& operator=(interface&&) = delete;
    ~interface() = default;

  private:
    const uint8_t always_zero_{};
    uint8_t alt_settings_{};
    uint8_t function_index_{};
    std::array<uint8_t, sizeof(std::uintptr_t) - 3> reserved_{};
    df::function* function_;
};
static_assert(sizeof(header) == sizeof(interface));

/// @brief Stores information of an endpoint in a configuration.
///
///        It has two variants:
///        - plain: The endpoint is served by the function, with direct transfers.
///        - stream: the core and an @ref stream::base pointer.
///          Its endpoint is served by the stream for as long as it's open, see @ref stream::base.
class alignas(std::uintptr_t) endpoint
{
  public:
    using index = uint8_t;
    using descriptor_type = standard::descriptor::endpoint;

    /// @brief  Construct a plain endpoint config element.
    /// @param  desc: the endpoint descriptor to use for this bulk or interrupt endpoint.
    ///         A bulk endpoint can't have mult bits. An isochronous endpoint must be streamed,
    ///         a plain one mustn't be opened.
    /// @param  unused: set to true if this endpoint doesn't transfer data,
    ///         but is required to be present in the configuration descriptor.
    // NOLINTNEXTLINE(*-explicit-constructor)
    endpoint(const descriptor_type& desc, bool unused = false)
    {
        encode_core(desc);
        core_.unused = unused;
        // NOLINTNEXTLINE(*-union-access)
        extension_.interval = desc.bInterval;
    }

    /// @brief  Construct a stream endpoint config element: @p stream serves the endpoint for as
    ///         long as it's open, see @ref stream::base.
    /// @param  desc: the endpoint descriptor at this speed, of a bulk or an isochronous endpoint.
    ///         Interrupt endpoints can't be streamed (there's no room for their interval).
    ///         For an isochronous endpoint, `wMaxPacketSize` is the largest of all alternate
    ///         settings (the stream tells each setting's own), `bInterval` must be 1 to 16,
    ///         and the synchronization and usage types are ignored: the stream supplies them.
    ///         For a bulk endpoint, `bInterval` is the HS bulk OUT NAK rate, which must be 0 or 1.
    /// @param  stream: the stream that serves the endpoint, it must outlive the configuration
    endpoint(const descriptor_type& desc, stream::base& stream);

    // the factories of the endpoint descriptor, so that config::endpoint::bulk() etc. keep working
    [[nodiscard]] constexpr static descriptor_type bulk(usb::endpoint::address addr, uint16_t mps,
                                                        uint8_t interval = 0)
    {
        return descriptor_type::bulk(addr, mps, interval);
    }
    [[nodiscard]] C2USB_STATIC_CONSTEXPR static descriptor_type
    bulk(usb::endpoint::address addr, usb::speed speed, bool may_nak = false)
    {
        return descriptor_type::bulk(addr, speed, may_nak);
    }
    [[nodiscard]] constexpr static descriptor_type interrupt(usb::endpoint::address addr,
                                                             uint16_t mps, uint8_t interval)
    {
        return descriptor_type::interrupt(addr, mps, interval);
    }
    [[nodiscard]] C2USB_STATIC_CONSTEXPR static descriptor_type
    interrupt(usb::endpoint::address addr, usb::speed speed, uint8_t interval)
    {
        return descriptor_type::interrupt(addr, speed, interval);
    }
    [[nodiscard]] constexpr static descriptor_type
    isochronous(usb::endpoint::address addr, uint16_t mps, usb::endpoint::isochronous::sync sync,
                usb::endpoint::isochronous::usage usage, uint8_t interval = 1,
                uint8_t additional_transactions = 0)
    {
        return descriptor_type::isochronous(addr, mps, sync, usage, interval,
                                            additional_transactions);
    }

    /// @brief  The per-alternate-setting attributes of an isochronous endpoint
    ///         (`bmAttributes` 5:2), which a stream supplies, see @ref stream::base.
    struct iso_attributes
    {
        usb::endpoint::isochronous::sync sync{usb::endpoint::isochronous::sync::NONE};
        usb::endpoint::isochronous::usage usage{usb::endpoint::isochronous::usage::DATA};
    };

    [[nodiscard]] bool valid() const { return number() != 0; }
    [[nodiscard]] bool unused() const { return not is_stream() and core_.unused; }
    /// @return true for the stream variant, whose endpoint is served by @ref stream()
    [[nodiscard]] bool is_stream() const { return core_.variant; }
    /// @return the stream that serves the endpoint, nullptr for the plain variant
    [[nodiscard]] stream::base* stream() const
    {
        // NOLINTNEXTLINE(*-union-access)
        return is_stream() ? stream_ : nullptr;
    }
    /// @return the endpoint address, as `bEndpointAddress`
    [[nodiscard]] usb::endpoint::address address() const
    {
        return usb::endpoint::address(static_cast<uint8_t>(core_.address_byte & 0x8FU));
    }
    [[nodiscard]] usb::endpoint::type type() const { return core_.type; }
    /// @return the size of a single packet (`wMaxPacketSize` 10:0)
    [[nodiscard]] uint16_t packet_size() const { return core_.packet_size; }
    /// @return the number of additional transactions per high-speed microframe
    ///         (`wMaxPacketSize` 12:11), always 0 for bulk endpoints
    [[nodiscard]] uint8_t additional_transactions() const { return core_.mult; }
    /// @return the `wMaxPacketSize` value of the descriptor, including the mult bits
    [[nodiscard]] uint16_t max_packet_size() const { return core_.max_packet_size; }
    /// @return the `bInterval` value of the descriptor
    [[nodiscard]] uint8_t interval() const
    {
        if (is_stream())
        {
            // a bulk endpoint only owns the lowest bit of the field
            const bool iso = type() == usb::endpoint::type::ISOCHRONOUS;
            return static_cast<uint8_t>((core_.stream_interval & (iso ? 0xFU : 1U)) +
                                        static_cast<unsigned>(iso));
        }
        // NOLINTNEXTLINE(*-union-access)
        return extension_.interval;
    }
    /// @return the endpoint descriptor of this endpoint, with the element's own values. For a
    ///         streamed endpoint these are the largest packet size of the alternate settings, and
    ///         no isochronous synchronization or usage type. The descriptor of an alternate
    ///         setting comes from @ref descriptor(uint8_t) const instead.
    [[nodiscard]] descriptor_type descriptor() const { return descriptor(max_packet_size(), {}); }
    /// @return the endpoint descriptor of this endpoint in @p alt_setting: a streamed endpoint
    ///         takes the setting's values from its stream, a plain one is the same in all of them
    [[nodiscard]] descriptor_type descriptor(uint8_t alt_setting) const;
    /// @return the endpoint descriptor of this endpoint, with the values of an alternate setting
    /// @param  setting_max_packet_size: the `wMaxPacketSize` of the setting (with the mult bits),
    ///         which mustn't exceed the element's (neither in the size, nor in the mult bits)
    /// @param  iso: the synchronization and usage types of the setting, only used for
    ///         isochronous endpoints
    [[nodiscard]] descriptor_type descriptor(uint16_t setting_max_packet_size,
                                             iso_attributes iso) const;
    // only works if the interface is used through the make_config() created object
    [[nodiscard]] const config::interface& interface() const;

    endpoint(const endpoint&) = delete;
    endpoint& operator=(const endpoint&) = delete;
    endpoint(endpoint&&) = delete;
    endpoint& operator=(endpoint&&) = delete;
    ~endpoint() = default;

  private:
    /// @brief  A 32-bit word stored in little-endian byte order, so that byte 0 of the element
    ///         is the address byte on any host.
    using word_type = std::conditional_t<std::endian::native == std::endian::little,
                                         bitfilled::host_integer<uint32_t>, le_uint32_t>;

    /// @brief  The 32-bit core, shared by all endpoint element variants.
    ///         The SuperSpeed fields are only reserved.
    struct core_word : word_type
    {
        BF_COPY_SUPERCLASS(core_word)
        BF_BITS(uint8_t, 0, 7) address_byte; // overlaps the number, the flags and the direction
        BF_BITS(uint8_t, 0, 3) number;
        BF_BITS(usb::endpoint::type, 4, 5) type;
        BF_BITS(bool, 6) unused; // plain only, reserved in the stream variant
        // bit 7: direction
        BF_BITS(uint16_t, 8, 20) max_packet_size; // packet_size and mult, as wMaxPacketSize
        BF_BITS(uint16_t, 8, 18) packet_size;
        BF_BITS(uint8_t, 19, 20) mult; // isochronous and interrupt, 0 for bulk
        // stream only. isochronous: bInterval - 1, bulk: bInterval (bit 21 only, 0 or 1)
        BF_BITS(uint8_t, 21, 24) stream_interval;
        // bits 22-26 of bulk: reserved, SuperSpeed MaxStreams
        // bits 25-26 of isochronous: reserved, SuperSpeed Mult
        // bit 25 of interrupt: reserved, SuperSpeed interrupt usage
        // bits 27-30: reserved, SuperSpeed bMaxBurst
        BF_BITS(bool, 31) variant; // 0: plain, 1: stream
    };
    /// @brief  The 32-bit extension of the plain endpoint element.
    struct extension_word : word_type
    {
        BF_COPY_SUPERCLASS(extension_word)
        BF_BITS(uint8_t, 0, 7) interval;
        // bits 8-31: reserved, room for a SuperSpeed wBytesPerInterval override
    };
    static_assert(sizeof(core_word) == 4, "the endpoint core must fit in 32 bits");
    static_assert(sizeof(extension_word) == 4);

    [[nodiscard]] uint8_t number() const { return core_.number; }

    /// @brief  Sets the core fields that both variants take from the descriptor.
    void encode_core(const descriptor_type& desc)
    {
        const auto addr = desc.address();
        const uint16_t mps = desc.wMaxPacketSize;
        const auto ep_type = desc.bmAttributes.type;
        assert((addr.number() != 0) and addr.valid());
        assert((static_cast<unsigned>(mps) >> 13U) == 0);
        assert(ep_type != usb::endpoint::type::CONTROL);
        assert((ep_type != usb::endpoint::type::BULK) or
               ((static_cast<unsigned>(mps) >> 11U) == 0));

        // clears bits 4-6, so type and unused must be set afterwards
        core_.address_byte = addr;
        core_.type = ep_type;
        core_.max_packet_size = mps;
    }

    core_word core_{};
    [[no_unique_address]] reserved_t<sizeof(std::uintptr_t) - 4> reserved_;
    // the variant bit of the core tells which member is active
    union
    {
        extension_word extension_{}; // plain
        stream::base* stream_;       // stream
    };
};
static_assert(sizeof(header) == sizeof(endpoint));

/// @brief  Common storage type for configuration elements. Its memory is accessed as the other
///         element types too, which strict aliasing would forbid without the attribute.
class [[gnu::may_alias]] alignas(std::uintptr_t) element
{
  public:
    constexpr element()
        : raw_()
    {}
#ifdef __cpp_lib_bit_cast
    // NOLINTNEXTLINE(*-explicit-constructor)
    constexpr element(const header& h)
        : raw_(std::bit_cast<decltype(raw_)>(h))
    {}
#else
    element(const header& h)
        : element(&h)
    {}
#endif
    // NOLINTNEXTLINE(*-explicit-constructor)
    element(const endpoint& e)
        : element(&e)
    {}
    // NOLINTNEXTLINE(*-explicit-constructor)
    element(const interface& i)
        : element(&i)
    {}
    constexpr bool operator==(const element&) const = default;

    // these methods are for the view specializations
    [[nodiscard]] constexpr static bool is_header([[maybe_unused]] const header& c)
    {
        return false;
    }
    [[nodiscard]] constexpr static bool is_interface(const interface& c) { return c.valid(); }
    [[nodiscard]] static bool is_endpoint(const endpoint& c) { return c.valid(); }
    [[nodiscard]] static bool is_active_endpoint(const endpoint& c)
    {
        return c.valid() and not c.unused();
    }
    [[nodiscard]] constexpr bool is_footer() const
    {
        // unlike operator==, this doesn't compile to a memcmp() call in each loop over a view
        return (raw_[0] | raw_[1]) == 0;
    }

  private:
    std::array<std::uintptr_t, sizeof(header) / sizeof(std::uintptr_t)> raw_;
    template <class T>
    // NOLINTNEXTLINE(*-explicit-constructor)
    element(const T* in) // NOLINTNEXTLINE(*-type-reinterpret-cast)
        : element(*reinterpret_cast<const element*>(in))
    {
        static_assert(sizeof(T) == sizeof(raw_));
    }
};
static_assert(sizeof(header) == sizeof(element));

/// @brief Terminating element of a configuration.
C2USB_STATIC_CONSTEXPR inline const element& footer()
{
    static const element cf;
    return cf;
}

template <size_t SIZE>
using elements = std::array<element, SIZE>;

template <size_t SIZE>
constexpr auto to_elements(element (&&a)[SIZE]) // NOLINT(*-avoid-c-arrays)
{
    return std::to_array<element>(std::move(a));
}

// configuration construction methods are in config_factory.hpp

template <class T>
using valid_test_method = bool (*)(const T&);

// NOLINTBEGIN(*-type-reinterpret-cast)

/// @brief  View type that allows iterating through the different configuration elements.
template <class T, bool (*VALID_TEST)(const T&), bool CONTINUE_ON_INVALID = true>
class view_base
{
  public:
    using value_type = T;
    using pointer = const T*;
    using reference = const T&;
    using const_pointer = const T*;
    using const_reference = const T&;

    class reverse_view
    {
      public:
        class iterator
        {
          public:
            using iterator_category = std::input_iterator_tag;
            using iterator_concept = std::input_iterator_tag;
            using value_type = T;
            using difference_type = std::ptrdiff_t;
            using pointer = const T*;
            using reference = const T&;

            iterator()
                : ptr_(reinterpret_cast<pointer>(&footer())), begin_(ptr_)
            {}
            iterator(pointer data, pointer begin)
                : ptr_(data), begin_(begin)
            {
                if (skip_position())
                {
                    (*this)++;
                }
            }
            iterator& operator++()
            {
                do // NOLINT(*-avoid-do-while)
                {
                    ptr_--;
                } while (skip_position());
                return *this;
            }
            iterator operator++(int)
            {
                iterator retval = *this;
                ++(*this);
                return retval;
            }
            reference operator*() const { return *ptr_; }
            pointer operator->() const { return ptr_; }
            bool operator==(const iterator& rhs) const
            {
                return (ptr_ == rhs.ptr_) or (is_footer() and rhs.is_footer());
            }
            bool operator!=(const iterator& rhs) const { return not(*this == rhs); }

          private:
            [[nodiscard]] bool valid() const { return VALID_TEST(*ptr_); }
            [[nodiscard]] constexpr bool is_footer() const
            {
                return reinterpret_cast<const element*>(ptr_)->is_footer();
            }
            [[nodiscard]] bool skip_position() const { return (ptr_ > begin_) and not valid(); }

            pointer ptr_;
            pointer /*const*/ begin_;
        };

        [[nodiscard]] iterator begin() const { return iterator(ptr() + size(), ptr()); }
        [[nodiscard]] iterator end() const { return iterator(ptr(), ptr()); }
        [[nodiscard]] size_t size() const
        {
            return view_base::safe_ptr<const config::header*>(ptr_)->config_size();
        }

      private:
        friend class view_base;
        constexpr explicit reverse_view(const_pointer ptr)
            : ptr_(ptr)
        {}

        [[nodiscard]] const_pointer ptr() const { return ptr_; }
        const_pointer ptr_;
    };

    class iterator
    {
      public:
        using iterator_category = std::input_iterator_tag;
        using iterator_concept = std::input_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = const T*;
        using reference = const T&;

        iterator()
            : ptr_(reinterpret_cast<pointer>(&footer()))
        {}
        explicit iterator(pointer data)
            : ptr_(data)
        {
            if (skip_position())
            {
                (*this)++;
            }
        }
        iterator& operator++()
        {
            if constexpr (CONTINUE_ON_INVALID)
            {
                do // NOLINT(*-avoid-do-while)
                {
                    ptr_++;
                } while (skip_position());
            }
            else
            {
                ptr_++;
                if (not valid())
                {
                    ptr_ = reinterpret_cast<pointer>(&footer());
                }
            }
            return *this;
        }
        iterator operator++(int)
        {
            iterator retval = *this;
            ++(*this);
            return retval;
        }
        reference operator*() const { return *ptr_; }
        pointer operator->() const { return ptr_; }
        bool operator==(const iterator& rhs) const
        {
            return (ptr_ == rhs.ptr_) or (is_footer() and rhs.is_footer());
        }
        /// The iterator only stops at valid elements, and at the end.
        bool operator==(std::default_sentinel_t /*end*/) const { return not valid(); }
        bool operator!=(const iterator& rhs) const { return not(*this == rhs); }

      private:
        [[nodiscard]] bool valid() const { return VALID_TEST(*ptr_); }
        [[nodiscard]] bool is_footer() const
        {
            return reinterpret_cast<const element*>(ptr_)->is_footer();
        }
        [[nodiscard]] bool skip_position() const { return not valid() and not is_footer(); }

        pointer ptr_;
    };
    using sentinel = std::default_sentinel_t;

    [[nodiscard]] auto begin() const { return iterator(safe_ptr(1)); }
    [[nodiscard]] sentinel end() const { return {}; }

    [[nodiscard]] const reverse_view& reverse() const
        requires CONTINUE_ON_INVALID
    {
        return reinterpret_cast<const reverse_view&>(*this);
    }

    template <class Predicate>
    [[nodiscard]] size_t count(Predicate p) const
    {
        size_t siz = 0;
        for (auto& item : *this)
        {
            if (p(item))
            {
                siz++;
            }
        }
        return siz;
    }
    [[nodiscard]] size_t count() const
    {
        return count([](const_reference) { return true; });
    }

    [[nodiscard]] size_t size() const
    {
        if constexpr (CONTINUE_ON_INVALID)
        {
            return info().config_size();
        }
        else
        {
            return count();
        }
    }

    constexpr bool operator==(const view_base&) const = default;

  protected:
    constexpr explicit view_base(const element* ptr)
        : ptr_(ptr)
    {}
    explicit view_base(reference& ref)
        : view_base(std::bit_cast<decltype(ptr_)>(&ref))
    {}

    [[nodiscard]] const config::header& info() const
        requires CONTINUE_ON_INVALID
    {
        return *reinterpret_cast<const config::header*>(safe_ptr());
    }

    template <typename Tout, typename Tin>
    [[nodiscard]] static Tout safe_ptr(Tin ptr, size_t offset = 0)
    {
        if (ptr != nullptr)
        {
            return reinterpret_cast<Tout>(ptr + offset);
        }
        return reinterpret_cast<Tout>(&footer());
    }
    [[nodiscard]] const_pointer safe_ptr(size_t offset = 0) const
    {
        return safe_ptr<const_pointer>(ptr_, offset);
    }

    // NOLINTNEXTLINE(*-non-private-member-variables-in-classes)
    const element* ptr_;
};

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#if __GNUC__ >= 13
#pragma GCC diagnostic ignored "-Wdangling-reference"
#endif
#endif

/// @brief  Allows iterating through a configuration's all interfaces.
class interface_view : public view_base<interface, &element::is_interface, true>
{
    using base = view_base<interface, element::is_interface, true>;
    friend class view;
    constexpr explicit interface_view(const element& elem)
        : base(&elem)
    {}

  public:
    using base::pointer;
    using base::reference;

    reference operator[](size_t n) const;
};

/// @brief  Allows iterating through a configuration's all endpoints.
template <bool (*VALID_TEST)(const endpoint&)>
class endpoint_view_base : public view_base<endpoint, VALID_TEST, true>
{
    using base = view_base<endpoint, VALID_TEST, true>;
    friend class view;
    constexpr explicit endpoint_view_base(const element& elem)
        : base(&elem)
    {}
    using pointer = base::pointer;
    using base::info;
    using base::ptr_;
    using base::safe_ptr;

  public:
    using iterator = base::iterator;
    using reference = base::reference;
    using base::begin;
    using base::end;
    using base::size;

    constexpr endpoint_view_base()
        : base(nullptr)
    {}

    [[nodiscard]] endpoint::index indexof(reference& ep) const
    {
        auto ptrdiff = std::distance(reinterpret_cast<pointer>(ptr_), &ep);
        assert((0 < ptrdiff) and (ptrdiff < info().config_size()));
        return ptrdiff;
    }

    reference operator[](endpoint::index n) const
    {
        assert((n < size()) and safe_ptr(n)->valid());
        return *safe_ptr(n);
    }

    [[nodiscard]] reference at(usb::endpoint::address addr) const
    {
        auto* ep = safe_ptr(1);
        for (size_t count = size(); count > 0; --count, ++ep)
        {
            if ((ep->address() == addr) and VALID_TEST(*ep))
            {
                return *ep;
            }
        }
        return *reinterpret_cast<pointer>(&footer());
    }
};

using endpoint_view = endpoint_view_base<&element::is_endpoint>;
using active_endpoint_view = endpoint_view_base<&element::is_active_endpoint>;

/// @brief  Allows iterating through an interface's configured endpoints.
class interface_endpoint_view : public view_base<endpoint, &element::is_endpoint, false>
{
    using base = view_base<endpoint, &element::is_endpoint, false>;
    friend class interface;
    explicit interface_endpoint_view(const interface& iface)
        : base(reinterpret_cast<const element*>(&iface))
    {}

  public:
    reference operator[](size_t n) const;
};

inline interface_endpoint_view interface::endpoints() const
{
    return interface_endpoint_view(*this);
}

/// @brief  The view provides a view of a single configuration
///         (or indicates no configuration, when its base pointer is null).
class view : protected view_base<header, &element::is_header, true>
{
    using base = view_base<header, &element::is_header, true>;

  public:
    constexpr bool operator==(const view&) const = default;
    [[nodiscard]] bool valid() const { return (info().config_size() > 0); }

    using base::info;
    // the returned views alias this object, so they must not be taken from a temporary
    [[nodiscard]] const interface_view& interfaces() const&
    {
        return reinterpret_cast<const interface_view&>(*this);
    }
    [[nodiscard]] const endpoint_view& endpoints() const&
    {
        return reinterpret_cast<const endpoint_view&>(*this);
    }
    [[nodiscard]] const active_endpoint_view& active_endpoints() const&
    {
        return reinterpret_cast<const active_endpoint_view&>(*this);
    }
    [[nodiscard]] const interface_view& interfaces() const&& = delete;
    [[nodiscard]] const endpoint_view& endpoints() const&& = delete;
    [[nodiscard]] const active_endpoint_view& active_endpoints() const&& = delete;

    template <size_t N>
    // NOLINTNEXTLINE(*-explicit-constructor)
    constexpr view(const elements<N>& config)
        : base(config.data())
    {}
    explicit view(const usb::df::config::element* const& config)
        : base(config)
    {}
    constexpr view()
        : base(nullptr)
    {}

    template <typename... Args>
    [[nodiscard]] constexpr static auto make_config_list_helper(const Args&... args)
    {
        return make_reference_array<const element>((*view(args).ptr_)...);
    }
};
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

/// @brief  Creates a reference array out of the input list of configuration views.
/// @tparam Args: deduced
/// @param  args: configuration views
/// @return nullptr-terminated pointer array, used to create @ref view_list
template <typename... Args>
[[nodiscard]] constexpr static auto make_config_list(const Args&... args)
{
    return view::make_config_list_helper(args...);
}

/// @brief  View over a container for collections of configurations,
///         that is created with @ref make_config_list
class view_list : public reference_array_view<const element, const view>
{
  public:
    template <std::size_t SIZE>
    // NOLINTNEXTLINE(*-explicit-constructor)
    constexpr view_list(const std::array<const element*, SIZE>& arr)
        : reference_array_view(arr)
    {}
    template <std::size_t SIZE>
    // NOLINTNEXTLINE(*-explicit-constructor)
    constexpr view_list(const std::array<view, SIZE>& arr)
        : view_list(*reinterpret_cast<const std::array<const element*, SIZE>*>(&arr))
    {}
    constexpr view_list() = default;
    template <typename... Targs>
    void for_all(void (function::*method)(Targs...), Targs... args) const
    {
        for (auto cfg : *this)
        {
            for (const auto& iface : cfg.interfaces())
            {
                (iface.function().*method)(args...);
            }
        }
    }
    template <typename... Targs1, typename... Targs2>
    [[nodiscard]] bool until_any(bool (function::*method)(Targs1...), Targs2&... args) const
    {
        for (auto cfg : *this)
        {
            for (const auto& iface : cfg.interfaces())
            {
                if ((iface.function().*method)(args...))
                {
                    return true;
                }
            }
        }
        return false;
    }
};
// NOLINTEND(*-type-reinterpret-cast)

} // namespace usb::df::config
