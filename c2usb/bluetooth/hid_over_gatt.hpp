// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include "bluetooth/gatt.hpp"
#include "bluetooth/hid_over_gatt_sci.hpp"
#include "hid/transport.hpp"
#include "usb/base.hpp"
#include "usb/class/hid.hpp"
#include <etl/delegate.h>
#include <hid/report.hpp>
#include <hid/report_protocol.hpp>

namespace bluetooth::hid_over_gatt
{

/// @brief  HID over GATT feature flags
enum class flags : uint8_t
{
    // clang-format off
    NONE                         = 0,
    REMOTE_WAKE                  = 1, // whether HID Device is capable of sending a wake-signal to a HID Host
    NORMALLY_CONNECTABLE         = 2, // whether HID Device will be advertising when bonded but not connected
    SCI_SUPPORTED                = 4, // whether HID Device supports the HID SCI feature
    SCI_LOW_POWER_MODE_SUPPORTED = 8, // whether HID Device supports the low power mode
}; // clang-format on
MAGIC_ENUM_DEFINE_BITWISE_OPERATORS(flags);

/// @brief  HID over GATT information payload
struct info
{
    usb::version bcdHID{usb::hid::SPEC_VERSION};
    usb::hid::country_code bCountryCode{};
    flags bFlags{};

    constexpr explicit info(flags flag = {}, usb::hid::country_code country_code = {})
        : bCountryCode(country_code), bFlags(flag)
    {}
};

/// @brief  HID over GATT session parameters also include the Bluetooth connection object
struct session_params : public ::hid::session::params
{
    ::bt_conn* conn{};
};

/// @brief  Events delivered through the Control Point characteristic
enum class event : uint8_t
{
    SUSPEND = 0,
    EXIT_SUSPEND = 1,
};

/// @brief  This class implements the HID over GATT protocol service.
///         To instantiate an object of this class, see @ref service_instance below.
class service : public hid::transport
{
  public:
    c2usb::result send_report(hid::session& sess, const std::span<const uint8_t>& data) override;
    c2usb::result receive_report(hid::session& sess, const std::span<uint8_t>& data,
                                 hid::report::type type = hid::report::type::OUTPUT) override;

    using power_event_delegate = etl::delegate<void(service&, event)>;
#if CONFIG_C2USB_HOGP_POWER_EVENT
    void set_power_event_delegate(const power_event_delegate& delegate)
    {
        power_event_delegate_ = delegate;
    }
#endif

  private:
    template <typename T, void (service::*FUNC)(T*)>
    static void for_each(T* data)
    {
        bt_gatt_foreach_attr_type(
            std::numeric_limits<uint16_t>::min(), std::numeric_limits<uint16_t>::max(),
            control_point_info().uuid, // this attribute is unique, and uses this as user_data
            nullptr, 0,
            [](const ::bt_gatt_attr* attr, uint16_t, void* user_data)
            {
                auto* self = static_cast<service*>(attr->user_data);
                (self->*FUNC)(const_cast<T*>(static_cast<std::remove_const_t<T>*>(user_data)));
                return (uint8_t)BT_GATT_ITER_CONTINUE;
            },
            static_cast<void*>(const_cast<std::remove_const_t<T>*>(data)));
    }

    [[nodiscard]] gatt::permissions access() const
    {
        return gatt::readwriteable_at(security_level_);
    }
    [[nodiscard]] gatt::permissions read_access() const
    {
        using namespace bluetooth::gatt;
        return access() & (permissions::READ | permissions::READ_AUTHEN |
                           permissions::READ_ENCRYPT | permissions::READ_LESC);
    }
    [[nodiscard]] gatt::permissions write_access() const
    {
        using namespace bluetooth::gatt;
        return access() & (permissions::WRITE | permissions::WRITE_AUTHEN |
                           permissions::WRITE_ENCRYPT | permissions::WRITE_LESC);
    }

    static const gatt::char_decl& report_map_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_REPORT_MAP_VAL>(), properties::READ};
        return info;
    }
    static const gatt::char_decl& hid_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_INFO_VAL>(), properties::READ};
        return info;
    }
    static const gatt::char_decl& protocol_mode_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_PROTOCOL_MODE_VAL>(),
                                    properties::READ | properties::WRITE_WITHOUT_RESP};
        return info;
    }
    static const gatt::char_decl& control_point_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_CTRL_POINT_VAL>(),
                                    properties::WRITE_WITHOUT_RESP};
        return info;
    }
    static const gatt::char_decl& input_report_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_REPORT_VAL>(),
                                    properties::READ | properties::NOTIFY};
        return info;
    }
    static const gatt::char_decl& output_report_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_REPORT_VAL>(),
                                    properties::READ | properties::WRITE |
                                        properties::WRITE_WITHOUT_RESP};
        return info;
    }
    static const gatt::char_decl& feature_report_info() { return output_report_info(); }
    static const gatt::char_decl& boot_keyboard_in_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_BOOT_KB_IN_REPORT_VAL>(),
                                    properties::READ | properties::NOTIFY};
        return info;
    }
    static const gatt::char_decl& boot_keyboard_out_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_BOOT_KB_OUT_REPORT_VAL>(),
                                    properties::READ | properties::WRITE |
                                        properties::WRITE_WITHOUT_RESP};
        return info;
    }
    static const gatt::char_decl& boot_mouse_in_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_BOOT_MOUSE_IN_REPORT_VAL>(),
                                    properties::READ | properties::NOTIFY};
        return info;
    }
#if CONFIG_C2USB_HOGP_SCI
    static const gatt::char_decl& sci_information_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_SCI_INFO_VAL>(), properties::READ};
        return info;
    }
    static const gatt::char_decl& sci_mode_info()
    {
        using namespace bluetooth::gatt;
        static const char_decl info{uuid16<BT_UUID_HIDS_SCI_MODE_VAL>(),
                                    properties::READ | properties::NOTIFY};
        return info;
    }
#endif

    [[nodiscard]] std::span<const gatt::attribute> attributes() const
    {
        // attributes are created as gatt::attribute
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
        return {static_cast<const gatt::attribute*>(gatt_service_.attrs), gatt_service_.attr_count};
    }

    static ssize_t get_report_map(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf,
                                  uint16_t len, uint16_t offset);

    static ssize_t get_protocol_mode(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf,
                                     uint16_t len, uint16_t offset);

    static ssize_t set_protocol_mode(::bt_conn* conn, const ::bt_gatt_attr* attr, void const* buf,
                                     uint16_t len, uint16_t offset, uint8_t flags);

    static ssize_t control_point_request(::bt_conn* conn, const ::bt_gatt_attr* attr,
                                         void const* buf, uint16_t len, uint16_t offset,
                                         uint8_t flags);

    static ssize_t get_hid_info(::bt_conn* conn, const gatt::attribute* attr, uint8_t* buf,
                                uint16_t len, uint16_t offset);
    static ssize_t get_sci_information(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf,
                                       uint16_t len, uint16_t offset);
    static ssize_t get_sci_mode(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf,
                                uint16_t len, uint16_t offset);

    static ssize_t get_report(::bt_conn* conn, const gatt::attribute* attr, uint8_t* buf,
                              uint16_t len, uint16_t offset);

    static ssize_t set_report(::bt_conn* conn, const gatt::attribute* attr, const uint8_t* buf,
                              uint16_t len, uint16_t offset, gatt::write_flags flag);

    static ssize_t get_boot_report(::bt_conn* conn, const gatt::attribute* attr, uint8_t* buf,
                                   uint16_t len, uint16_t offset);

    static ssize_t set_boot_report(::bt_conn* conn, const gatt::attribute* attr, const uint8_t* buf,
                                   uint16_t len, uint16_t offset, gatt::write_flags flag);

    static ssize_t ccc_cfg_write(::bt_conn* conn, const gatt::attribute* attr,
                                 gatt::ccc_flags flags);

    static hid::report::properties report_attr_props(const gatt::attribute* attr);

    gatt::attribute::builder add_input_report(gatt::attribute::builder attr_tail,
                                              gatt::ccc_store* ccc, hid::report::properties props)
    {
        ccc->cfg_write = [](::bt_conn* conn, const ::bt_gatt_attr* attr, uint16_t flags)
        {
            // attributes are created as gatt::attribute
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
            return ccc_cfg_write(conn, static_cast<const gatt::attribute*>(attr),
                                 static_cast<gatt::ccc_flags>(flags));
        };

        return attr_tail
            .characteristic(input_report_info(), read_access(), &service::get_report, nullptr, this)
            .descriptor(uuid16<BT_UUID_HIDS_REPORT_REF_VAL>(), read_access(),
                        &gatt::attribute::read_value<hid::report::selector>, nullptr,
                        gatt::value_to_pointer(props))
            .ccc_descriptor(*ccc, access());
    }
    gatt::attribute::builder add_output_report(gatt::attribute::builder attr_tail,
                                               hid::report::properties props)
    {
        return attr_tail
            .characteristic(output_report_info(), access(), &service::get_report,
                            &service::set_report, this)
            .descriptor(uuid16<BT_UUID_HIDS_REPORT_REF_VAL>(), read_access(),
                        &gatt::attribute::read_value<hid::report::selector>, nullptr,
                        gatt::value_to_pointer(props));
    }
    gatt::attribute::builder add_feature_report(gatt::attribute::builder attr_tail,
                                                hid::report::properties props)
    {
        return attr_tail
            .characteristic(feature_report_info(), access(), &service::get_report,
                            &service::set_report, this)
            .descriptor(uuid16<BT_UUID_HIDS_REPORT_REF_VAL>(), read_access(),
                        &gatt::attribute::read_value<hid::report::selector>, nullptr,
                        gatt::value_to_pointer(props));
    }

    /// @brief Finds the first input report characteristic declaration matching the predicate.
    template <typename TPred>
    [[nodiscard]] const gatt::attribute* find_input_report(TPred pred) const
    {
        // input reports are placed first in the report section, and are identified by their CCC
        // (the attribute after the report reference); stop at the end of the attribute array
        const size_t count = report_attribute_count(hid::report::type::INPUT);
        auto attrs = attributes();
        for (size_t i = base_attribute_count();
             ((i + count) <= attrs.size()) and
             (attrs[i + report_reference_offset() + 1].uuid == &uuid16<BT_UUID_GATT_CCC_VAL>());
             i += count)
        {
            if (pred(&attrs[i]))
            {
                return &attrs[i];
            }
        }
        return nullptr;
    }
    [[nodiscard]] const gatt::attribute* input_report_attr(::hid::report::id::type id) const;
    [[nodiscard]] const gatt::attribute* input_boot_attr(hid::boot::mode bm) const;

    void notify_callback(::bt_conn* conn, const gatt::attribute* attr);

    [[nodiscard]] size_t report_data_offset() const
    {
        // report ID is not included in report characteristic data exchange
        return app_.report_info().uses_report_ids() ? sizeof(::hid::report::id) : 0;
    }

    struct conn_session
    {
        ::bt_conn* conn{};
        session_slot slot{}; // the session can be missing, when only the SCI mode is set
#if CONFIG_C2USB_HOGP_SCI
        sci_mode pending_sci_mode{};
        sci_mode active_sci_mode{};
#endif
    };
    /// @brief Starts a session in the given protocol, or switches the existing one to it.
    conn_session& make_session(::bt_conn* conn, hid::protocol prot);
    /// @brief Returns the existing session (in its current protocol), or starts one in Report mode.
    conn_session& ensure_session(::bt_conn* conn);
    void restore_session(::bt_conn* conn);
    void disconnected(::bt_conn* conn);

    static ssize_t get_report_data(hid::session& sess, hid::report::properties props, uint8_t* buf,
                                   uint16_t len, uint16_t offset);
    static ssize_t set_report_data(conn_session& conns, hid::report::properties props,
                                   const uint8_t* buf, uint16_t len, uint16_t offset);

    hid::application& app_;
    std::array<conn_session, CONFIG_BT_MAX_CONN> sessions_{};
    gatt::optional_service gatt_service_;
#if CONFIG_C2USB_HOGP_POWER_EVENT
    power_event_delegate power_event_delegate_{};
#endif
    const security security_level_;
#if CONFIG_C2USB_HID_BOOT_PROTOCOL
    const hid::boot::mode boot_mode_;
    [[nodiscard]] auto boot_mode() const { return boot_mode_; }
#else
    auto boot_mode() const { return hid::boot::mode::NONE; }
#endif
#if CONFIG_C2USB_HOGP_SCI
    gatt::ccc_store sci_mode_ccc_{};
    std::span<const sci_mode_params> sci_mode_params_;
    static inline sci_attributes<CONFIG_C2USB_HOGP_MAX_CONN_INTERVAL_GROUPS> sci_attributes_{};

    bool set_sci_mode(::bt_conn* conn, sci_mode mode);
    struct connection_rate_params
    {
        ::bt_conn* conn{};
        const bt_conn_le_conn_rate_changed* params{};
    };
    void connection_rate_changed(const connection_rate_params* params);
#endif

  protected:
    std::span<gatt::attribute>
    fill_attributes(const std::span<const hid::report::properties>& report_table,
                    const std::span<gatt::attribute>& attrs, const std::span<gatt::ccc_store>& cccs,
                    hid_over_gatt::info desc)
    {
        auto* ccc_ptr = cccs.data();

        // base service attributes
        auto attr_tail =
            gatt::attribute::builder(attrs.data())
                .primary_service(uuid16<BT_UUID_HIDS_VAL>())
#if 1 // use the generic implementation
                .characteristic(
                    report_map_info(), read_access(),
                    &gatt::attribute::read_range<hid::report_protocol::descriptor_view_type>,
                    nullptr, &app_.report_info().descriptor)
#else
                .characteristic(report_map_info(), read_access(), &service::get_report_map, nullptr,
                                this)
#endif
#if CONFIG_C2USB_HOGP_SCI
                // the SCI flags depend on the controller's support, which is known at runtime
                .characteristic(hid_info(), read_access(), &service::get_hid_info, nullptr,
                                gatt::value_to_pointer(desc))
#else
                .characteristic(hid_info(), read_access(), desc)
#endif
                .characteristic(control_point_info(), write_access(), nullptr,
                                &service::control_point_request, this)

#if CONFIG_C2USB_HOGP_SCI
                .characteristic(sci_information_info(), read_access(),
                                &service::get_sci_information, nullptr, this)
                .characteristic(sci_mode_info(), read_access(), &service::get_sci_mode, nullptr,
                                this)
                .ccc_descriptor(sci_mode_ccc_, access())
#endif
            ;

        assert(attr_tail.data() == (attrs.data() + base_attribute_count()));

        // report protocol attributes, input reports must come first (see find_input_report())
        assert(
            std::ranges::is_partitioned(report_table, [](const hid::report::properties& p)
                                        { return p.selector.type() == hid::report::type::INPUT; }));
        for (auto props : report_table)
        {
            switch (props.selector.type())
            {
            case hid::report::type::INPUT:
                attr_tail = add_input_report(attr_tail, ccc_ptr, props);
                ccc_ptr++;
                break;
            case hid::report::type::OUTPUT:
                attr_tail = add_output_report(attr_tail, props);
                break;
            case hid::report::type::FEATURE:
                attr_tail = add_feature_report(attr_tail, props);
                break;
            default:
                assert(false);
                break;
            }
        }

        // boot protocol attributes
        if (IS_ENABLED(CONFIG_C2USB_HID_BOOT_PROTOCOL) and (boot_mode() != hid::boot::mode::NONE))
        {
            attr_tail = attr_tail.characteristic(protocol_mode_info(), access(),
                                                 &service::get_protocol_mode,
                                                 &service::set_protocol_mode, this);

            if ((uint8_t(boot_mode()) & uint8_t(hid::boot::mode::KEYBOARD)) != 0)
            {
                ccc_ptr->cfg_write = [](::bt_conn* conn, const ::bt_gatt_attr* attr, uint16_t flags)
                {
                    // attributes are created as gatt::attribute
                    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
                    return ccc_cfg_write(conn, static_cast<const gatt::attribute*>(attr),
                                         static_cast<gatt::ccc_flags>(flags));
                };
                attr_tail =
                    attr_tail
                        .characteristic(boot_keyboard_out_info(), access(),
                                        &service::get_boot_report, &service::set_boot_report, this)
                        .characteristic(boot_keyboard_in_info(), read_access(),
                                        &service::get_boot_report, nullptr, this)
                        .ccc_descriptor(*ccc_ptr, access());
                ccc_ptr++;
            }
            if ((uint8_t(boot_mode()) & uint8_t(hid::boot::mode::MOUSE)) != 0)
            {
                ccc_ptr->cfg_write = [](::bt_conn* conn, const ::bt_gatt_attr* attr, uint16_t flags)
                {
                    // attributes are created as gatt::attribute
                    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
                    return ccc_cfg_write(conn, static_cast<const gatt::attribute*>(attr),
                                         static_cast<gatt::ccc_flags>(flags));
                };
                attr_tail = attr_tail
                                .characteristic(boot_mouse_in_info(), read_access(),
                                                &service::get_boot_report, nullptr, this)
                                .ccc_descriptor(*ccc_ptr, access());
                ccc_ptr++;
            }
        }
        assert(attr_tail.data() == (attrs.data() + attrs.size()));
        assert(ccc_ptr == (cccs.data() + cccs.size()));

        return attrs;
    }

    constexpr service(hid::application& app, security level,
                      const std::span<gatt::attribute>& attrs,
#if CONFIG_C2USB_HOGP_SCI
                      const std::span<const sci_mode_params> sci_modes,
#endif
                      [[maybe_unused]] auto boot_mode = hid::boot::mode::NONE)
        : app_(app),
          gatt_service_(attrs),
          security_level_(level)
#if CONFIG_C2USB_HID_BOOT_PROTOCOL
          ,
          boot_mode_(boot_mode)
#endif
#if CONFIG_C2USB_HOGP_SCI
          ,
          sci_mode_params_(sci_modes)
#endif
    {}

    static constexpr size_t base_attribute_count()
    {
        return 1   // service
               + 2 // report map
               + 2 // HID info
               + 2 // control point
               +
               IS_ENABLED(CONFIG_C2USB_HOGP_SCI) * (2 * 2 + 1); // SCI information and mode with CCC
        ;
    }
    [[nodiscard]] const gatt::attribute* sci_mode_attr() const
    {
        return attributes().data() + base_attribute_count() - 3;
    }
    static constexpr size_t boot_attribute_count(hid::report::type type)
    {
        return 2                                               // report characteristic
               + ((type == hid::report::type::INPUT) ? 1 : 0); // CCC
    }
    static constexpr size_t report_attribute_count(hid::report::type type)
    {
        return boot_attribute_count(type) + 1; // report reference
    }
    static constexpr size_t report_reference_offset() { return 2; }
    static constexpr size_t boot_mode_attribute_count(hid::boot::mode boot)
    {
        if (boot == hid::boot::mode::NONE)
        {
            return 0;
        }
        size_t count = 2; // protocol mode characteristic
        if ((uint8_t(boot) & uint8_t(hid::boot::mode::KEYBOARD)) != 0)
        {
            count += boot_attribute_count(hid::report::type::INPUT) +
                     boot_attribute_count(hid::report::type::OUTPUT);
        }
        if ((uint8_t(boot) & uint8_t(hid::boot::mode::MOUSE)) != 0)
        {
            count += boot_attribute_count(hid::report::type::INPUT);
        }
        return count;
    }
    // function bodies are a complete-class context, so the static members are usable here
    static constexpr void check_boot_attribute_counts()
    {
        static_assert(boot_mode_attribute_count(hid::boot::mode::NONE) == 0);
        static_assert(boot_mode_attribute_count(hid::boot::mode::KEYBOARD) == 7);
        static_assert(boot_mode_attribute_count(hid::boot::mode::MOUSE) == 5);
        static_assert(boot_mode_attribute_count(hid::boot::mode(uint8_t(hid::boot::mode::KEYBOARD) |
                                                                uint8_t(hid::boot::mode::MOUSE))) ==
                      10);
    }
    static constexpr size_t attribute_count(const ::hid::report_protocol_properties& props,
                                            auto boot = hid::boot::mode::NONE)
    {
        size_t size = base_attribute_count();
        size += report_attribute_count(hid::report::type::INPUT) * props.input_report_count;
        size += report_attribute_count(hid::report::type::OUTPUT) * props.output_report_count;
        size += report_attribute_count(hid::report::type::FEATURE) * props.feature_report_count;
        size += boot_mode_attribute_count(boot);
        return size;
    }
    static constexpr size_t ccc_count(const hid::report_protocol_properties& props,
                                      auto boot = hid::boot::mode::NONE)
    {
        return props.input_report_count +
               ((uint8_t(boot) & uint8_t(hid::boot::mode::KEYBOARD)) != 0) +
               ((uint8_t(boot) & uint8_t(hid::boot::mode::MOUSE)) != 0);
    }

  public:
#if CONFIG_BT_GATT_DYNAMIC_DB
    /// @brief Registers the service at runtime (instead of using static_service()),
    ///        preferably before bt_enable().
    bool start() { return gatt_service_.start(); }
    /// @brief Unregisters the service.
    bool stop() { return gatt_service_.stop(); }
    [[nodiscard]] bool active() const { return gatt_service_.active(); }
#endif

    [[nodiscard]] ::bt_conn* get_session_conn(const hid::session& sess) const
    {
        auto it = std::ranges::find_if(sessions_, [&](const conn_session& s)
                                       { return s.slot.get() == &sess; });
        return (it != sessions_.end()) ? it->conn : nullptr;
    }
    hid::session* get_session(::bt_conn* conn) const
    {
        auto it =
            std::ranges::find_if(sessions_, [&](const conn_session& s) { return s.conn == conn; });
        return (it != sessions_.end()) ? it->slot.get() : nullptr;
    }
    [[nodiscard]] auto session_count() const
    {
        return std::ranges::count_if(sessions_,
                                     [](const conn_session& s) { return s.slot.get() != nullptr; });
    }

    static void connect_callback(bt_conn* conn, uint8_t err);
#ifdef CONFIG_BT_SMP
    static void security_changed_callback(::bt_conn* conn, bt_security_t level,
                                          bt_security_err err);
#endif
#if CONFIG_C2USB_HOGP_SCI
    static void fetch_sci_attributes();
    static void connection_rate_callback(::bt_conn* conn, uint8_t status,
                                         const ::bt_conn_le_conn_rate_changed* params);
#endif
    static void disconnect_callback(::bt_conn* conn, uint8_t reason);
};

/// @brief  This class creates the HID over GATT service with the necessary storage.
/// @tparam REPORT_DESCRIPTOR: the HID report descriptor as a byte array
/// @tparam BOOT: the boot protocol mode(s) to support (if any)
#if CONFIG_C2USB_HID_BOOT_PROTOCOL
template <auto REPORT_DESCRIPTOR, auto BOOT = hid::boot::mode::NONE>
#else
template <auto REPORT_DESCRIPTOR>
#endif
class service_instance : public service
{
    static constexpr ::hid::report_protocol_properties REPORT_PROPS{
        hid::rdf::ce_descriptor_view{REPORT_DESCRIPTOR}};
    static constexpr auto REPORT_TABLE = hid::make_report_properties_table<REPORT_DESCRIPTOR>();

#ifndef CONFIG_C2USB_HID_BOOT_PROTOCOL
    static constexpr auto BOOT = hid::boot::mode::NONE;
#endif
    std::array<gatt::attribute, attribute_count(REPORT_PROPS, BOOT)> attributes_;
    std::array<gatt::ccc_store, ccc_count(REPORT_PROPS, BOOT)> ccc_stores_;

  public:
#ifndef CONFIG_C2USB_HOGP_SCI
    constexpr service_instance(hid::application& app, security level,
                               flags f = (flags)((uint8_t)flags::REMOTE_WAKE |
                                                 (uint8_t)flags::NORMALLY_CONNECTABLE),
                               usb::hid::country_code country = {})
        : service(app, level, attributes_, BOOT)
    {
        fill_attributes(REPORT_TABLE, attributes_, ccc_stores_, hid_over_gatt::info(f, country));
    }
#else
    constexpr service_instance(
        hid::application& app, security level,
        flags f = (flags)((uint8_t)flags::REMOTE_WAKE | (uint8_t)flags::NORMALLY_CONNECTABLE),
        const std::span<const sci_mode_params>& sci_modes = sci_mode_params::recommended_set())
        : service(app, level, attributes_, sci_modes, BOOT)
    {
        // low power sci mode is optional
        if (auto it = std::ranges::find_if(sci_modes, [](const sci_mode_params& p)
                                           { return p.mode == sci_mode::LOW_POWER; });
            it != sci_modes.end())
        {
            f = (flags)((uint8_t)f | (uint8_t)flags::SCI_SUPPORTED |
                        (uint8_t)flags::SCI_LOW_POWER_MODE_SUPPORTED);
        }
        else
        {
            f = (flags)(((uint8_t)f | (uint8_t)flags::SCI_SUPPORTED) &
                        ~(uint8_t)flags::SCI_LOW_POWER_MODE_SUPPORTED);
        }
        fill_attributes(REPORT_TABLE, attributes_, ccc_stores_, hid_over_gatt::info(f));
    }
#endif

    // same result, without indirection
    // NOLINTNEXTLINE(bugprone-derived-method-shadowing-base-method)
    [[nodiscard]] constexpr std::span<const gatt::attribute> attributes() const
    {
        return {attributes_};
    }

    // to be assigned as:
    // static const STRUCT_SECTION_ITERABLE(bt_gatt_service_static, hop_svc) =
    [[nodiscard]] constexpr ::bt_gatt_service_static static_service() const
    {
        return ::bt_gatt_service_static{
            .attrs = attributes_.data(),
            .attr_count = attributes_.size(),
        };
    }
    // only use either static_service() or the dynamic registration (service::start()), not both
};

} // namespace bluetooth::hid_over_gatt
