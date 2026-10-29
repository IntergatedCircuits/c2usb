// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <bit>
#include <optional>
#include <span>
#if __has_include("zephyr/bluetooth/gatt.h")
#include <zephyr/bluetooth/gatt.h>
#else
#error "Unsupported platform"
#endif
#include "bluetooth/assigned_numbers.hpp"
#include "bluetooth/base.hpp"
#include "bluetooth/uuid.hpp"
#include "c2usb.hpp"
#include <magic_enum/magic_enum.hpp>
#include <magic_enum/magic_enum_bitwise.hpp>
#include <sized_unsigned.hpp>

namespace bluetooth::att
{
// NOLINTNEXTLINE(cppcoreguidelines-use-enum-class): ATT error codes are used as raw values
enum error : uint8_t
{
    SUCCESS = 0x00,
    INVALID_HANDLE = 0x01,
    READ_NOT_PERMITTED = 0x02,
    WRITE_NOT_PERMITTED = 0x03,
    INVALID_PDU = 0x04,
    AUTHENTICATION = 0x05,
    NOT_SUPPORTED = 0x06,
    INVALID_OFFSET = 0x07,
    AUTHORIZATION = 0x08,
    PREPARE_QUEUE_FULL = 0x09,
    ATTRIBUTE_NOT_FOUND = 0x0a,
    ATTRIBUTE_NOT_LONG = 0x0b,
    ENCRYPTION_KEY_SIZE = 0x0c,
    INVALID_ATTRIBUTE_LEN = 0x0d,
    UNLIKELY = 0x0e,
    INSUFFICIENT_ENCRYPTION = 0x0f,
    UNSUPPORTED_GROUP_TYPE = 0x10,
    INSUFFICIENT_RESOURCES = 0x11,
    DB_OUT_OF_SYNC = 0x12,
    VALUE_NOT_ALLOWED = 0x13,
    WRITE_REQ_REJECTED = 0xfc,
    CCC_IMPROPER_CONF = 0xfd,
    PROCEDURE_IN_PROGRESS = 0xfe,
    OUT_OF_RANGE = 0xff,
};

inline ssize_t error_to_ssize(std::optional<error> err, size_t len)
{
    return (err.has_value() and (*err != att::error::SUCCESS)) ? BT_GATT_ERR(*err)
                                                               : static_cast<ssize_t>(len);
}

} // namespace bluetooth::att

// https://docs.zephyrproject.org/latest/connectivity/bluetooth/api/gatt.html
namespace bluetooth::gatt
{
enum struct permissions : uint16_t
{
    NONE = ::bt_gatt_perm::BT_GATT_PERM_NONE,
    READ = ::bt_gatt_perm::BT_GATT_PERM_READ,
    WRITE = ::bt_gatt_perm::BT_GATT_PERM_WRITE,
    PREPARE_WRITE = ::bt_gatt_perm::BT_GATT_PERM_PREPARE_WRITE,
    READ_ENCRYPT = ::bt_gatt_perm::BT_GATT_PERM_READ_ENCRYPT,
    WRITE_ENCRYPT = ::bt_gatt_perm::BT_GATT_PERM_WRITE_ENCRYPT,
    READ_AUTHEN = ::bt_gatt_perm::BT_GATT_PERM_READ_AUTHEN,
    WRITE_AUTHEN = ::bt_gatt_perm::BT_GATT_PERM_WRITE_AUTHEN,
    READ_LESC = ::bt_gatt_perm::BT_GATT_PERM_READ_LESC,
    WRITE_LESC = ::bt_gatt_perm::BT_GATT_PERM_WRITE_LESC,
};
MAGIC_ENUM_DEFINE_BITWISE_OPERATORS(permissions);

constexpr permissions readable_at(security level)
{
    switch (level)
    {
    case security::L1_NONE:
        return permissions::READ;
    case security::L2_UNAUTH_ENC:
        return permissions::READ_ENCRYPT;
    case security::L3_AUTH_ENC:
        return permissions::READ_AUTHEN;
    case security::L4_LE_SC:
        return permissions::READ_LESC;
    default:
        return permissions::NONE;
    }
}

constexpr permissions writeable_at(security level)
{
    switch (level)
    {
    case security::L1_NONE:
        return permissions::WRITE;
    case security::L2_UNAUTH_ENC:
        return permissions::WRITE_ENCRYPT;
    case security::L3_AUTH_ENC:
        return permissions::WRITE_AUTHEN;
    case security::L4_LE_SC:
        return permissions::WRITE_LESC;
    default:
        return permissions::NONE;
    }
}

constexpr permissions readwriteable_at(security level)
{
    switch (level)
    {
    case security::L1_NONE:
        return static_cast<permissions>(static_cast<uint16_t>(permissions::READ) |
                                        static_cast<uint16_t>(permissions::WRITE));
    case security::L2_UNAUTH_ENC:
        return static_cast<permissions>(static_cast<uint16_t>(permissions::READ_ENCRYPT) |
                                        static_cast<uint16_t>(permissions::WRITE_ENCRYPT));
    case security::L3_AUTH_ENC:
        return static_cast<permissions>(static_cast<uint16_t>(permissions::READ_AUTHEN) |
                                        static_cast<uint16_t>(permissions::WRITE_AUTHEN));
    case security::L4_LE_SC:
        return static_cast<permissions>(static_cast<uint16_t>(permissions::READ_LESC) |
                                        static_cast<uint16_t>(permissions::WRITE_LESC));
    default:
        return permissions::NONE;
    }
}

enum struct properties : uint8_t
{
    NONE = 0,
    BROADCAST = BT_GATT_CHRC_BROADCAST,
    READ = BT_GATT_CHRC_READ,
    WRITE_WITHOUT_RESP = BT_GATT_CHRC_WRITE_WITHOUT_RESP,
    WRITE = BT_GATT_CHRC_WRITE,
    NOTIFY = BT_GATT_CHRC_NOTIFY,
    INDICATE = BT_GATT_CHRC_INDICATE,
    EXT_PROP = BT_GATT_CHRC_EXT_PROP,
};
MAGIC_ENUM_DEFINE_BITWISE_OPERATORS(properties);

enum struct write_flags : uint8_t
{
    NONE = 0,
    PREPARE = BT_GATT_WRITE_FLAG_PREPARE,
    COMMAND = BT_GATT_WRITE_FLAG_CMD,
    EXECUTE = BT_GATT_WRITE_FLAG_EXECUTE,
};
MAGIC_ENUM_DEFINE_BITWISE_OPERATORS(write_flags);

struct attribute;

// NOLINTNEXTLINE(performance-enum-size): matches Zephyr's CCC value type
enum struct ccc_flags : uint16_t
{
    NONE = 0,
    NOTIFY = BT_GATT_CCC_NOTIFY,
    INDICATE = BT_GATT_CCC_INDICATE,
};
MAGIC_ENUM_DEFINE_BITWISE_OPERATORS(ccc_flags);

#ifdef BT_GATT_CCC_MANAGED_USER_DATA_INIT
using ccc_store_base = ::bt_gatt_ccc_managed_user_data;
#else
using ccc_store_base = ::_bt_gatt_ccc;
#endif

/// @brief This class stores the context information for GATT CCC descriptors,
///        which have different value per connected client.
struct ccc_store : ccc_store_base
{
    constexpr ccc_store() = default;

    template <void (*CHANGED)(const ::bt_gatt_attr*, ccc_flags) = nullptr,
              std::optional<att::error> (*CFG_WRITE)(::bt_conn*, const ::bt_gatt_attr*,
                                                     ccc_flags) = nullptr,
              bool (*CFG_MATCH)(::bt_conn*, const ::bt_gatt_attr*) = nullptr>
    static constexpr ccc_store create()
    {
        ccc_store store{};
        store.cfg_changed = CHANGED == nullptr ? nullptr
                                               : [](const ::bt_gatt_attr* attr, uint16_t flags)
        {
            return CHANGED(attr, static_cast<ccc_flags>(flags));
        };
        store.cfg_write = CFG_WRITE == nullptr
                              ? nullptr
                              : [](::bt_conn* conn, const ::bt_gatt_attr* attr, uint16_t flags)
        {
            return error_to_ssize(CFG_WRITE(conn, attr, static_cast<ccc_flags>(flags)),
                                  sizeof(flags));
        };
        store.cfg_match = CFG_MATCH;
        return store;
    }

    [[nodiscard]] constexpr size_t cfg_size() const { return sizeof(cfg) / sizeof(cfg[0]); }
};

/// @brief This class stores the GATT characteristic declaration information.
class char_decl : public ::bt_gatt_chrc
{
  public:
    constexpr char_decl(const bluetooth::uuid& id, gatt::properties props, uint16_t handle = 0)
        : bt_gatt_chrc{
              .uuid = &id,
              .value_handle = handle,
              .properties = static_cast<decltype(std::declval<::bt_gatt_chrc>().properties)>(props),
          }
    {}
};

/// @brief Values that can be stored by value in a pointer-sized context
///        (e.g. an opaque @c void* user data field).
template <typename T>
concept PointerStorable =
    std::is_trivially_copyable_v<T> and (not std::is_pointer_v<T>) and
    (sizeof(T) <= sizeof(std::uintptr_t)) and requires { typename sized_unsigned_t<sizeof(T)>; };

/// @brief Stores a small value inside a pointer, instead of pointing to it.
///        The value is zero-extended to pointer size, so it can be narrowed back to any
///        smaller type with @ref pointer_to_value, independently of the platform's pointer size.
/// @tparam TPtr the pointer type to store the value in
/// @param value the value to store
/// @return pointer holding the value (not dereferenceable)
template <typename TPtr = void*, PointerStorable T>
    requires std::is_pointer_v<TPtr>
[[nodiscard]] constexpr TPtr value_to_pointer(T value) noexcept
{
    static_assert(sizeof(TPtr) == sizeof(std::uintptr_t));
    return std::bit_cast<TPtr>(
        static_cast<std::uintptr_t>(std::bit_cast<sized_unsigned_t<sizeof(T)>>(value)));
}

/// @brief Retrieves a value stored by @ref value_to_pointer.
/// @tparam T the stored value's type
/// @param ptr pointer holding the value
/// @return the stored value
template <PointerStorable T, typename TPtr>
    requires std::is_pointer_v<TPtr>
[[nodiscard]] constexpr T pointer_to_value(TPtr ptr) noexcept
{
    static_assert(sizeof(TPtr) == sizeof(std::uintptr_t));
    return std::bit_cast<T>(
        static_cast<sized_unsigned_t<sizeof(T)>>(std::bit_cast<std::uintptr_t>(ptr)));
}

/// @brief This class encapsulates the generic GATT attribute functionality.
struct attribute : ::bt_gatt_attr
{
    using read_fn = ssize_t (*)(::bt_conn*, const attribute*, uint8_t*, uint16_t, uint16_t);
    using write_fn = ssize_t (*)(::bt_conn*, const attribute*, const uint8_t*, uint16_t, uint16_t,
                                 write_flags);

    constexpr attribute() = default;

    // NOLINTBEGIN(cppcoreguidelines-pro-type-member-init,cppcoreguidelines-pro-type-const-cast):
    // the C struct base is initialized with designated initializers, user_data is non-const in C
    template <typename T>
    constexpr attribute(const bluetooth::uuid& uuid, gatt::permissions perm,
                        ::bt_gatt_attr_read_func_t read, ::bt_gatt_attr_write_func_t write,
                        T* user_data = nullptr)
        : bt_gatt_attr{
              .uuid = &uuid,
              .read = read,
              .write = write,
              .user_data = static_cast<void*>(const_cast<std::remove_const_t<T>*>(user_data)),
              .handle = 0,
              .perm = static_cast<std::underlying_type_t<decltype(perm)>>(perm),
          }
    {}

    template <typename T>
    attribute(const bluetooth::uuid& uuid, gatt::permissions perm, read_fn read, write_fn write,
              T* user_data = nullptr)
        : bt_gatt_attr{
              .uuid = &uuid,
              .read = reinterpret_cast<::bt_gatt_attr_read_func_t>(read),
              .write = reinterpret_cast<::bt_gatt_attr_write_func_t>(write),
              .user_data = static_cast<void*>(const_cast<std::remove_const_t<T>*>(user_data)),
              .handle = 0,
              .perm = static_cast<std::underlying_type_t<decltype(perm)>>(perm),
          }
    {}

    template <typename T>
    constexpr attribute(const bluetooth::uuid& uuid, gatt::permissions perm, T user_value)
        requires PointerStorable<T>
        : bt_gatt_attr{
              .uuid = &uuid,
              .read = &attribute::read_value<T>,
              .write = nullptr,
              .user_data = value_to_pointer(user_value),
              .handle = 0,
              .perm = static_cast<std::underlying_type_t<decltype(perm)>>(perm),
          }
    {}

    constexpr attribute(const bluetooth::uuid& uuid, gatt::permissions perm, const char* user_value)
        : bt_gatt_attr{
              .uuid = &uuid,
              .read = &attribute::read_string,
              .write = nullptr,
              .user_data = static_cast<void*>(const_cast<char*>(user_value)),
              .handle = 0,
              .perm = static_cast<std::underlying_type_t<decltype(perm)>>(perm),
          }
    {}
    // NOLINTEND(cppcoreguidelines-pro-type-member-init,cppcoreguidelines-pro-type-const-cast)

    template <typename T>
    [[nodiscard]] T user_value() const
    {
        return pointer_to_value<T>(user_data);
    }

    template <typename T>
    static ssize_t read_value(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf, uint16_t len,
                              uint16_t offset)
    {
        // attributes are created as gatt::attribute
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
        auto value = static_cast<const attribute*>(attr)->user_value<T>();
        return bt_gatt_attr_read(conn, attr, buf, len, offset, &value, sizeof(T));
    }

    template <typename T>
    static ssize_t read_range(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf, uint16_t len,
                              uint16_t offset)
    {
        auto* range = static_cast<T*>(attr->user_data);
        return bt_gatt_attr_read(conn, attr, buf, len, offset, range->data(), range->size());
    }

    template <size_t SIZE>
    static ssize_t read_static_data(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf,
                                    uint16_t len, uint16_t offset)
    {
        return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data, SIZE);
    }

    static ssize_t read_string(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf, uint16_t len,
                               uint16_t offset)
    {
        if (attr->user_data == nullptr)
        {
            return 0;
        }
        return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data,
                                 ::strlen(static_cast<const char*>(attr->user_data)));
    }

    bool ccc_active(::bt_conn* conn, ccc_flags flag) const
    {
        return bt_gatt_is_subscribed(conn, this, static_cast<uint16_t>(flag));
    }

    template <typename T>
    c2usb::result notify(const std::span<const uint8_t>& data, ::bt_gatt_complete_func_t cb,
                         T* user_data = nullptr, ::bt_conn* conn = nullptr) const
    {
        ::bt_gatt_notify_params params{
            .attr = this,
            .data = static_cast<const void*>(data.data()),
            .len = static_cast<uint16_t>(data.size()),
            .func = cb,
            .user_data = static_cast<void*>(const_cast<std::remove_const_t<T>*>(user_data)),
        };
        return c2usb::result(bt_gatt_notify_cb(conn, &params));
    }

    c2usb::result notify(const std::span<const uint8_t>& data, ::bt_conn* conn = nullptr) const
    {
        return notify<std::nullptr_t>(data, nullptr, nullptr, conn);
    }

    /// @brief  Indication parameters, owned by the stack while an indication is in flight.
    ///
    ///         The stack keeps using the parameters passed to indicate() until it calls their
    ///         destroy callback, from the Bluetooth RX thread. Until then the object
    ///         must stay valid, and must not be passed to indicate() again: reusing it while
    ///         in flight corrupts the stack's reference counting, and the destroy callback
    ///         then comes too early or never.
    ///         If indicate() fails, there is no destroy callback, and the object can be reused
    ///         right away. The exception is indicating all subscribed connections:
    ///         it can fail after some indications were sent, those are still finished with
    ///         the destroy callback, see broadcast_pending().
    ///         The callbacks are bound at compile time by create(), which adds no storage
    ///         to the stack's parameters.
    class indication : private ::bt_gatt_indicate_params
    {
        friend struct attribute;

      public:
        using result_callback = void (*)(::bt_conn*, indication&, bluetooth::att::error);
        using destroy_callback = void (*)(indication&);

        /// @brief  Creates indication parameters with the given callbacks.
        /// @tparam ResultCb called with each connection's confirmation result, or nullptr
        /// @tparam DestroyCb called when the stack has finished with the parameters, or nullptr
        /// @return the indication parameters
        template <result_callback ResultCb = nullptr, destroy_callback DestroyCb = nullptr>
        [[nodiscard]] static constexpr indication create()
        {
            ::bt_gatt_indicate_func_t func = nullptr;
            ::bt_gatt_indicate_params_destroy_t destroy = nullptr;
            if constexpr (ResultCb != nullptr)
            {
                func = &indication::result_trampoline<ResultCb>;
            }
            if constexpr (DestroyCb != nullptr)
            {
                destroy = &indication::destroy_trampoline<DestroyCb>;
            }
            return indication(func, destroy);
        }

        /// @brief  Tells whether an indication to all subscribed connections is in flight.
        ///         Only valid for indications sent with a nullptr connection, as the stack
        ///         leaves its private counter set when an indication to a single connection
        ///         fails.
        /// @return true until all connections, that an indication was sent to, finished it
        [[nodiscard]] bool broadcast_pending() const { return _ref != 0; }

      private:
        constexpr indication(::bt_gatt_indicate_func_t func,
                             ::bt_gatt_indicate_params_destroy_t destroy)
            : ::bt_gatt_indicate_params{.func = func, .destroy = destroy}
        {}

        // the stack calls these with its own types, the parameters are the base of this class
        template <result_callback ResultCb>
        static void result_trampoline(::bt_conn* conn, ::bt_gatt_indicate_params* params,
                                      uint8_t err)
        {
            ResultCb(conn, static_cast<indication&>(*params),
                     static_cast<bluetooth::att::error>(err));
        }
        template <destroy_callback DestroyCb>
        static void destroy_trampoline(::bt_gatt_indicate_params* params)
        {
            DestroyCb(static_cast<indication&>(*params));
        }
    };

    /// @brief  Sends an indication of the attribute's value.
    /// @param  data the value to indicate, copied by the stack before the call returns
    /// @param  ind the indication parameters, see the indication class for their lifetime
    /// @param  conn the connection to indicate, or nullptr for all subscribed connections
    /// @return the result of the GATT indication, -ENOTCONN if there was no subscribed
    ///         connection to indicate
    c2usb::result indicate(const std::span<const uint8_t>& data, indication& ind,
                           ::bt_conn* conn = nullptr) const
    {
        ind.attr = this;
        ind.data = static_cast<const void*>(data.data());
        ind.len = static_cast<uint16_t>(data.size());
        return c2usb::result(bt_gatt_indicate(conn, &ind));
    }

    /// @brief This class provides a convenience to initialize a GATT attributes array.
    class builder
    {
      public:
        explicit constexpr builder(gatt::attribute* attr)
            : attr_(attr)
        {}

        constexpr gatt::attribute* data() { return attr_; }

        /// @brief  Creates a primary service attribute.
        /// @param  uuid service type UUID
        /// @return builder to continue setting the attribute array
        [[nodiscard]] C2USB_STATIC_CONSTEXPR builder primary_service(const bluetooth::uuid& uuid)
        {
            *attr_ = gatt::attribute(uuid16<BT_UUID_GATT_PRIMARY_VAL>(), permissions::READ,
                                     bt_gatt_attr_read_service, nullptr, &uuid);
            return builder(attr_ + 1);
        }

        /// @brief  Creates a characteristic using two attributes.
        /// @tparam T user data's deduced type
        /// @tparam TRead read method's deduced type
        /// @tparam TWrite write method's deduced type
        /// @param  info characteristic declaration
        /// @param  perm characteristic value attribute access permissions
        /// @param  read the reader method gets called by GATT to get the characteristic value
        /// @param  write the writer method gets called by GATT to set the characteristic value
        /// @param  user_data context pointer
        /// @return builder to continue setting the attribute array
        template <typename T, typename TRead, typename TWrite>
        [[nodiscard]] C2USB_STATIC_CONSTEXPR builder characteristic(const char_decl& info,
                                                                    permissions perm, TRead read,
                                                                    TWrite write,
                                                                    T* user_data = nullptr)
        {
            *attr_ = gatt::attribute(uuid16<BT_UUID_GATT_CHRC_VAL>(), permissions::READ,
                                     bt_gatt_attr_read_chrc, nullptr, &info);
            *(attr_ + 1) = gatt::attribute(*info.uuid, perm, read, write, user_data);
            return builder(attr_ + 2);
        }

        /// @brief  Creates a characteristic with a fixed value, using two attributes.
        /// @tparam T the fixed value's deduced type
        /// @param  info characteristic declaration
        /// @param  perm characteristic value attribute access permissions
        /// @param  value fixed value
        /// @return builder to continue setting the attribute array
        template <typename T>
        [[nodiscard]] C2USB_STATIC_CONSTEXPR builder characteristic(const char_decl& info,
                                                                    permissions perm, T value)
        {
            *attr_ = gatt::attribute(uuid16<BT_UUID_GATT_CHRC_VAL>(), permissions::READ,
                                     bt_gatt_attr_read_chrc, nullptr, &info);
            *(attr_ + 1) = gatt::attribute(*info.uuid, perm, value);
            return builder(attr_ + 2);
        }

        /// @brief  Creates a descriptor with a fixed value.
        /// @tparam T the fixed value's deduced type
        /// @param  uuid descriptor type UUID
        /// @param  perm descriptor attribute access permissions
        /// @param  value fixed value
        /// @return builder to continue setting the attribute array
        template <typename T>
        [[nodiscard]] C2USB_STATIC_CONSTEXPR builder descriptor(const bluetooth::uuid& uuid,
                                                                permissions perm, T value)
        {
            *attr_ = gatt::attribute(uuid, perm, value);
            return builder(attr_ + 1);
        }

        template <typename T>
        [[nodiscard]] C2USB_STATIC_CONSTEXPR builder descriptor(const bluetooth::uuid& uuid,
                                                                permissions perm,
                                                                ::bt_gatt_attr_read_func_t read,
                                                                ::bt_gatt_attr_write_func_t write,
                                                                T* user_data = nullptr)
        {
            *attr_ = gatt::attribute(uuid, perm, read, write, user_data);
            return builder(attr_ + 1);
        }

        /// @brief  Creates a Client Characteristic Configuration descriptor.
        /// @param  ccc the CCC context object
        /// @param  perm descriptor attribute access permissions
        /// @return builder to continue setting the attribute array
        [[nodiscard]] C2USB_STATIC_CONSTEXPR builder ccc_descriptor(ccc_store& ccc,
                                                                    permissions perm)
        {
            *attr_ = gatt::attribute(uuid16<BT_UUID_GATT_CCC_VAL>(), perm, bt_gatt_attr_read_ccc,
                                     bt_gatt_attr_write_ccc, &ccc);
            return builder(attr_ + 1);
        }

      protected:
        // used by derived builders
        // NOLINTNEXTLINE(cppcoreguidelines-non-private-member-variables-in-classes)
        gatt::attribute* attr_;
    };
};

/// @brief Characteristic Presentation Format descriptor value.
class char_presentation_format
{
  public:
    constexpr char_presentation_format(
        core::format format, core::unit unit, core::instance description, int8_t exponent = 0,
        core::name_space name_space = core::name_space::bluetooth_sig)
        : format_(format),
          exponent_(exponent),
          unit_(static_cast<uint16_t>(unit)),
          name_space_(name_space),
          description_(description.value)
    {}

    [[nodiscard]] const uint8_t* data() const { return std_layout_cast<const uint8_t*>(this); }

  private:
    core::format format_{};
    int8_t exponent_{};
    le_uint16_t unit_;
    core::name_space name_space_{};
    le_uint16_t description_;
};
// the descriptor value is read as the raw object
static_assert(sizeof(char_presentation_format) == 7);

/// @brief This class manages the registration of GATT services.
///        Requires the CONFIG_BT_GATT_DYNAMIC_DB to be set.
class optional_service : public ::bt_gatt_service
{
#if CONFIG_BT_GATT_DYNAMIC_DB
    bool registered_{};
#endif

  public:
    constexpr explicit optional_service(const std::span<gatt::attribute>& attrs)
        : bt_gatt_service{
              .attrs = attrs.data(),
              .attr_count = attrs.size(),
          }
    {}
    // the stack links the registered object into its service list, so it must stay in place
    optional_service(const optional_service&) = delete;
    optional_service& operator=(const optional_service&) = delete;
    optional_service(optional_service&&) = delete;
    optional_service& operator=(optional_service&&) = delete;
#if CONFIG_BT_GATT_DYNAMIC_DB
    [[nodiscard]] bool active() const { return registered_; }
    bool start()
    {
        if (!registered_)
        {
            registered_ = bt_gatt_service_register(this) == 0;
        }
        return registered_;
    }
    bool stop()
    {
        if (registered_)
        {
            registered_ = !(bt_gatt_service_unregister(this) == 0);
        }
        return !registered_;
    }
    ~optional_service() { stop(); }
#else
    ~optional_service() = default;
    // not static with CONFIG_BT_GATT_DYNAMIC_DB
    // NOLINTNEXTLINE(readability-convert-member-functions-to-static)
    [[nodiscard]] bool active() const { return true; }
#endif
};

} // namespace bluetooth::gatt
