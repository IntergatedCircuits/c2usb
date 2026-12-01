// SPDX-License-Identifier: MPL-2.0
#include "bluetooth/hid_over_gatt.hpp"
#include <ranges>
#include <hid/app/keyboard.hpp>
#include <hid/app/mouse.hpp>
#include <zephyr/logging/log.h>
#if CONFIG_C2USB_HOGP_SCI
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#endif

LOG_MODULE_REGISTER(hogp, CONFIG_C2USB_HOGP_LOG_LEVEL);

using namespace magic_enum::bitwise_operators;
using namespace hid;

namespace bluetooth::hid_over_gatt
{

#if CONFIG_C2USB_HID_BOOT_PROTOCOL
/// @brief Provides a zero-filled report, for reads of reports that aren't active
///        in the current protocol mode.
static ssize_t empty_report(hid::report::properties props, uint8_t* buf, uint16_t len,
                            uint16_t offset)
{
    // the report ID is not part of the characteristic value
    const size_t size =
        props.size - ((props.selector.id() != 0) ? sizeof(props.selector.id()) : 0);
    if (offset > size)
    {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    len = std::min<uint16_t>(len, size - offset);
    std::fill_n(buf, len, 0);
    return static_cast<ssize_t>(len);
}
#endif

service::conn_session& service::make_session(::bt_conn* conn, hid::protocol prot)
{
    auto it = std::ranges::find_if(sessions_, [&](const auto& s) { return s.conn == conn; });
    if (it == sessions_.end())
    {
        it = std::ranges::find_if(sessions_, [](const auto& s) { return s.conn == nullptr; });
        assert((it != sessions_.end()) and "no free conn_session slots");
    }
    const session_params params{this, channel::BT_GATT,
                                (prot == hid::protocol::BOOT) ? boot_mode() : hid::boot::mode::NONE,
                                conn};
    it->conn = conn;
    if ((it->session == nullptr) or (it->session->boot_protocol() != params.boot_protocol))
    {
        // a new session is started, the receive buffers of the previous one are invalid
        it->rx_buffers_ = {};
    }
    // the application may call receive_report() before start() assigns it->session
    starting_ = &*it;
    transport::start(app_, it->session, params);
    starting_ = nullptr;
    return *it;
}

service::conn_session& service::ensure_session(::bt_conn* conn)
{
    auto it = std::ranges::find_if(sessions_, [&](const auto& s) { return s.conn == conn; });
    if ((it != sessions_.end()) and (it->session != nullptr))
    {
        // keep the current protocol, only a Protocol Mode write may change it
        return *it;
    }
    // Report Protocol Mode is the default after connection establishment
    return make_session(conn, hid::protocol::REPORT);
}

ssize_t service::get_report_map(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf,
                                uint16_t len, uint16_t offset)
{
    auto* self = static_cast<service*>(attr->user_data);
    auto desc = self->app_.report_info().descriptor;
    return bt_gatt_attr_read(conn, attr, buf, len, offset, const_cast<uint8_t*>(desc.data()),
                             desc.size());
}

ssize_t service::get_protocol_mode(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf,
                                   uint16_t len, uint16_t offset)
{
    auto* self = static_cast<service*>(attr->user_data);
    auto* sess = self->get_session(conn);
    auto protocol = (sess != nullptr) ? sess->protocol() : hid::protocol::REPORT;
    LOG_DBG("get protocol: %u", static_cast<uint8_t>(protocol));
    return bt_gatt_attr_read(conn, attr, buf, len, offset,
                             c2usb::std_layout_cast<uint8_t*>(&protocol), sizeof(protocol));
}

ssize_t service::set_protocol_mode(::bt_conn* conn, const ::bt_gatt_attr* attr, void const* buf,
                                   uint16_t len, uint16_t offset, uint8_t flags)
{
    auto* self = static_cast<service*>(attr->user_data);
    if (offset > 0)
    {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    if (len != sizeof(hid::protocol))
    {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }

    auto protocol = *(const hid::protocol*)buf;
    if (!magic_enum::enum_contains<hid::protocol>(protocol))
    {
        return BT_GATT_ERR(BT_ATT_ERR_NOT_SUPPORTED);
    }
    self->make_session(conn, protocol);
    LOG_INF("protocol set to: %u", static_cast<uint8_t>(protocol));
    return len;
}

ssize_t service::control_point_request(::bt_conn* conn, const ::bt_gatt_attr* attr, void const* buf,
                                       uint16_t len, uint16_t offset, uint8_t flags)
{
    if (offset > 0)
    {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    if (len != sizeof(uint8_t))
    {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }

    auto cmd = *(const uint8_t*)buf;
    LOG_INF("control point set: %u", cmd);
    switch (cmd)
    {
    case uint8_t(event::SUSPEND):
    case uint8_t(event::EXIT_SUSPEND):
#if CONFIG_C2USB_HOGP_POWER_EVENT
        if (auto* self = static_cast<service*>(attr->user_data); self->power_event_delegate_)
        {
            self->power_event_delegate_(*self, static_cast<event>(cmd));
        }
#endif
        return len;
#if defined(CONFIG_C2USB_HOGP_SCI)
    case uint8_t(sci_mode::DEFAULT):
    case uint8_t(sci_mode::FAST):
    case uint8_t(sci_mode::FULL_RANGE):
    case uint8_t(sci_mode::LOW_POWER):
        return static_cast<service*>(attr->user_data)
                       ->set_sci_mode(conn, static_cast<sci_mode>(cmd))
                   ? len
                   : BT_GATT_ERR(BT_ATT_ERR_NOT_SUPPORTED);
#endif
    default:
        return BT_GATT_ERR(BT_ATT_ERR_NOT_SUPPORTED);
    }
}

hid::report::properties service::report_attr_props(const gatt::attribute* attr)
{
    if (attr[report_reference_offset() - 1].uuid == &uuid16<BT_UUID_HIDS_REPORT_REF_VAL>())
    {
        return attr[report_reference_offset() - 1].user_value<report::properties>();
    }
#if CONFIG_C2USB_HID_BOOT_PROTOCOL
    if (attr->uuid == &uuid16<BT_UUID_HIDS_BOOT_KB_IN_REPORT_VAL>())
    {
        return hid::report::properties{hid::report::selector(report::type::INPUT),
                                       sizeof(hid::app::keyboard::boot_input_report)};
    }
    if (attr->uuid == &uuid16<BT_UUID_HIDS_BOOT_KB_OUT_REPORT_VAL>())
    {
        return hid::report::properties{hid::report::selector(report::type::OUTPUT),
                                       sizeof(hid::app::keyboard::boot_output_report)};
    }
    if (attr->uuid == &uuid16<BT_UUID_HIDS_BOOT_MOUSE_IN_REPORT_VAL>())
    {
        return hid::report::properties{hid::report::selector(report::type::INPUT),
                                       sizeof(hid::app::mouse::boot_report)};
    }
#endif
    assert(false and "unknown report attribute");
    return hid::report::properties{};
}

ssize_t service::get_report(::bt_conn* conn, const gatt::attribute* attr, uint8_t* buf,
                            uint16_t len, uint16_t offset)
{
    auto props = report_attr_props(attr);
    LOG_DBG("get report %x, size:%u, offset:%u", std::bit_cast<uint16_t>(props.selector), len,
            offset);
    auto* self = static_cast<service*>(attr->user_data);
    auto& sess = *self->ensure_session(conn).session;
#if CONFIG_C2USB_HID_BOOT_PROTOCOL
    // give an empty report if report protocol isn't active
    if (sess.protocol() != hid::protocol::REPORT)
    {
        return empty_report(props, buf, len, offset);
    }
#endif
    return self->get_report_data(sess, props, buf, len, offset);
}

ssize_t service::get_report_data(hid::session& sess, hid::report::properties props, uint8_t* buf,
                                 uint16_t len, uint16_t offset)
{
    auto data = sess.get_report(props.selector, std::span<uint8_t>(buf, len));
    if (data.empty())
    {
        return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
    }
    size_t report_offset = 0;
    if (props.selector.id() != 0)
    {
        report_offset = sizeof(props.selector.id());
    }
    if ((report_offset + offset) > data.size())
    {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    auto begin = data.data() + report_offset + offset;
    len = std::min<uint16_t>(len, data.size() - report_offset - offset);
    std::move(begin, begin + len, buf);
    return static_cast<ssize_t>(len);
}

ssize_t service::set_report(::bt_conn* conn, const gatt::attribute* attr, const uint8_t* buf,
                            uint16_t len, uint16_t offset, gatt::write_flags flag)
{
    auto props = report_attr_props(attr);
    LOG_DBG("set report %x, size:%u, offset:%u", std::bit_cast<uint16_t>(props.selector), len,
            offset);

    auto* self = static_cast<service*>(attr->user_data);
    auto& conns = self->ensure_session(conn);
#if CONFIG_C2USB_HID_BOOT_PROTOCOL
    // report characteristics are only writable in Report Protocol Mode
    if (conns.session->protocol() != hid::protocol::REPORT)
    {
        return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
    }
#endif
    return self->set_report_data(conns, props, buf, len, offset);
}

ssize_t service::set_report_data(conn_session& conns, hid::report::properties props,
                                 const uint8_t* buf, uint16_t len, uint16_t offset)
{
    auto buffer = conns.rx_buffers_[props.selector.type()];

    // the data must not exceed report size, nor the provided buffer's size
    auto size = std::min<uint16_t>(buffer.size(), props.size);

    const size_t report_offset = (props.selector.id() != 0) ? sizeof(props.selector.id()) : 0;
    // no receive buffer is registered (or it can't even hold the report ID)
    if (buffer.empty() or (size <= report_offset))
    {
        return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
    }
    const size_t max_len = size - report_offset;
    if (offset > max_len)
    {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    if (len > (max_len - offset))
    {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }
    if (report_offset != 0)
    {
        buffer[0] = props.selector.id();
    }
    std::copy_n(buf, len, buffer.data() + report_offset + offset);

    // when size is reached, consider report data complete, pass to application
    if ((report_offset + offset + len) >= size)
    {
        conns.rx_buffers_[props.selector.type()] = {};
        conns.session->set_report(props.selector.type(), buffer);
    }
    return static_cast<ssize_t>(len);
}

#if CONFIG_C2USB_HID_BOOT_PROTOCOL
ssize_t service::get_boot_report(::bt_conn* conn, const gatt::attribute* attr, uint8_t* buf,
                                 uint16_t len, uint16_t offset)
{
    auto props = report_attr_props(attr);
    LOG_DBG("get boot report %x, size:%u, offset:%u", std::bit_cast<uint16_t>(props.selector), len,
            offset);
    auto* self = static_cast<service*>(attr->user_data);
    auto* sess = self->get_session(conn);

    // give an empty report if boot protocol isn't active
    if ((sess == nullptr) or (sess->protocol() != hid::protocol::BOOT))
    {
        return empty_report(props, buf, len, offset);
    }
    return self->get_report_data(*sess, props, buf,
                                 // use the boot report size as an indication of whether the
                                 // boot keyboard or mouse report is requested
                                 std::min<uint16_t>(len, props.size), offset);
}

ssize_t service::set_boot_report(::bt_conn* conn, const gatt::attribute* attr, const uint8_t* buf,
                                 uint16_t len, uint16_t offset, gatt::write_flags flag)
{
    auto props = report_attr_props(attr);
    LOG_DBG("set boot report %x, size:%u, offset:%u", std::bit_cast<uint16_t>(props.selector), len,
            offset);

    auto* self = static_cast<service*>(attr->user_data);
    auto it = std::ranges::find_if(self->sessions_, [&](const auto& s) { return s.conn == conn; });

    // reject write if boot protocol isn't active
    if ((it == self->sessions_.end()) or (it->session == nullptr) or
        (it->session->protocol() != hid::protocol::BOOT))
    {
        return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
    }
    return self->set_report_data(*it, props, buf, len, offset);
}

const gatt::attribute* service::input_boot_attr(hid::boot::mode bm) const
{
    if ((boot_mode() & bm) == hid::boot::mode::NONE)
    {
        return nullptr;
    }
    // boot section layout: protocol mode (2), [keyboard output (2), keyboard input (3)],
    // [mouse input (3)]
    auto attrs = attributes();
    size_t idx = attrs.size() - boot_mode_attribute_count(boot_mode()) + 2;
    if ((uint8_t(boot_mode()) & uint8_t(hid::boot::mode::KEYBOARD)) != 0)
    {
        idx += boot_attribute_count(report::type::OUTPUT);
        if (bm == hid::boot::mode::KEYBOARD)
        {
            return &attrs[idx + 1];
        }
        idx += boot_attribute_count(report::type::INPUT);
    }
    return &attrs[idx + 1];
}
#endif

const gatt::attribute* service::input_report_attr(hid::report::id::type id) const
{
    report::selector sel{report::type::INPUT, id};
    const auto* attr = find_input_report(
        [&](const gatt::attribute* a)
        { return a[report_reference_offset()].user_value<report::selector>() == sel; });
    return (attr != nullptr) ? attr + 1 : nullptr;
}

c2usb::result service::receive_report(session& sess, const std::span<uint8_t>& data,
                                      report::type type)
{
    auto it = std::ranges::find_if(sessions_, [&](const auto& s) { return s.session == &sess; });
    conn_session* conns = (it != sessions_.end()) ? &*it : nullptr;
    if (conns == nullptr)
    {
        // race condition at make_session():
        // session constructor can call before it is added to the sessions_ array
        conns = starting_;
    }
    if (conns == nullptr)
    {
        return c2usb::result::connection_reset;
    }
    conns->rx_buffers_[type] = data;
    return c2usb::result::ok;
}

/// @brief Translates the GATT notification errors to the session contract.
static c2usb::result notify_result(int err)
{
    switch (err)
    {
    case 0:
        return c2usb::result::ok;
    case -ENOTCONN:
        return c2usb::result::connection_reset;
    case -EPERM: // the link doesn't have the required security level
        return c2usb::result::permission_denied;
    case -ENOMEM: // no TX buffer available
    case -ENOBUFS:
    case -EAGAIN: // the stack isn't ready, or the client isn't change-aware yet
        return c2usb::result::device_or_resource_busy;
    default:
        return c2usb::result(err);
    }
}

c2usb::result service::send_report(session& sess, const std::span<const uint8_t>& data)
{
    const gatt::attribute* attr = nullptr;
    size_t offset = 0;
    if (!IS_ENABLED(CONFIG_C2USB_HID_BOOT_PROTOCOL) or sess.protocol() == protocol::REPORT)
    {
        offset = report_data_offset();
        attr = input_report_attr(offset ? data.front() : 0);
    }
#if CONFIG_C2USB_HID_BOOT_PROTOCOL
    else if (data.size() == sizeof(hid::app::keyboard::boot_input_report))
    {
        attr = input_boot_attr(hid::boot::mode::KEYBOARD);
    }
    else if (data.size() == sizeof(hid::app::mouse::boot_report))
    {
        attr = input_boot_attr(hid::boot::mode::MOUSE);
    }
#endif
    if (attr == nullptr)
    {
        return c2usb::result::invalid_argument;
    }

    auto it = std::ranges::find_if(sessions_, [&](const auto& s) { return s.session == &sess; });
    if (it == sessions_.end())
    {
        return c2usb::result::connection_reset;
    }
    // read the connection only once: a concurrent disconnect clears the slot,
    // and a nullptr connection would make bt_gatt_notify_cb() send to all subscribed peers
    ::bt_conn* conn = it->conn;
    if (conn == nullptr)
    {
        return c2usb::result::connection_reset;
    }
    if (::bt_conn_info info{}; (bt_conn_get_info(conn, &info) != 0) or
                               (info.state != BT_CONN_STATE_CONNECTED))
    {
        return c2usb::result::connection_reset;
    }
    // check these up front, as the notify errors are ambiguous
    if (!bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY))
    {
        return c2usb::result::not_connected;
    }
    auto payload = data.subspan(offset);
    // ATT Handle Value Notification header: opcode (1) + attribute handle (2)
    constexpr size_t att_notify_header_size = 3;
    if (payload.size() > (bt_gatt_get_mtu(conn) - att_notify_header_size))
    {
        return c2usb::result::message_size;
    }

    return notify_result(attr->notify(
        payload,
        [](::bt_conn* conn, void* user_data)
        {
            auto* attr = static_cast<const gatt::attribute*>(user_data);
            auto* self = static_cast<service*>(attr->user_data);
            self->notify_callback(conn, attr);
        },
        attr, conn));
}

void service::notify_callback(::bt_conn* conn, const gatt::attribute* attr)
{
    auto selector = report_attr_props(attr).selector;
    LOG_DBG("input report %x sent", std::bit_cast<uint16_t>(selector));

    if (auto it = std::ranges::find_if(sessions_, [&](const auto& s) { return s.conn == conn; });
        (it != sessions_.end()) and (it->session != nullptr))
    {
        it->session->send_report_callback(selector, c2usb::result::ok);
    }
}

ssize_t service::ccc_cfg_write(::bt_conn* conn, const gatt::attribute* attr, gatt::ccc_flags flags)
{
    attr -= 1; // distance between characteristic value and ccc descriptor (in boot mode)
    if (!IS_ENABLED(CONFIG_C2USB_HID_BOOT_PROTOCOL) or
        (attr->uuid == &uuid16<BT_UUID_HIDS_REPORT_REF_VAL>()))
    {
        attr -= 1; // skip the report reference descriptor if it's present
    }
    auto* self = static_cast<service*>(attr->user_data);

    LOG_DBG("CCC %x set: %u", std::bit_cast<uint16_t>(report_attr_props(attr).selector),
            static_cast<uint16_t>(flags));
    // the CCC configuration doesn't determine the protocol, only a Protocol Mode write does;
    // start a session (in the default protocol) when the host subscribes
    if (flags != gatt::ccc_flags::NONE)
    {
        self->ensure_session(conn);
    }
    return sizeof(flags);
}

#if CONFIG_C2USB_HOGP_SCI
ssize_t service::get_hid_info(::bt_conn* conn, const gatt::attribute* attr, uint8_t* buf,
                              uint16_t len, uint16_t offset)
{
    auto value = attr->user_value<info>();
    if (sci_attributes_.min_supported_conn_interval == 0)
    {
        // the controller doesn't support SCI (or the support couldn't be read)
        value.bFlags = static_cast<flags>(
            static_cast<uint8_t>(value.bFlags) &
            ~static_cast<uint8_t>(static_cast<uint8_t>(flags::SCI_SUPPORTED) |
                                  static_cast<uint8_t>(flags::SCI_LOW_POWER_MODE_SUPPORTED)));
    }
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &value, sizeof(value));
}

ssize_t service::get_sci_information(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf,
                                     uint16_t len, uint16_t offset)
{
    if (sci_attributes_.min_supported_conn_interval == 0)
    {
        return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
    }
    return bt_gatt_attr_read(conn, attr, buf, len, offset,
                             c2usb::std_layout_cast<const uint8_t*>(&sci_attributes_),
                             offsetof(decltype(sci_attributes_), groups) +
                                 sci_attributes_.num_groups * sizeof(sci_attributes_.groups[0]));
}

ssize_t service::get_sci_mode(::bt_conn* conn, const ::bt_gatt_attr* attr, void* buf, uint16_t len,
                              uint16_t offset)
{
    auto* self = static_cast<service*>(attr->user_data);
    auto it = std::ranges::find_if(self->sessions_, [&](const auto& s) { return s.conn == conn; });
    if (it == self->sessions_.end())
    {
        uint8_t mode = uint8_t(sci_mode::NONE);
        return bt_gatt_attr_read(conn, attr, buf, len, offset, &mode, sizeof(mode));
    }
    return bt_gatt_attr_read(conn, attr, buf, len, offset,
                             c2usb::std_layout_cast<const uint8_t*>(&it->active_sci_mode_),
                             sizeof(it->active_sci_mode_));
}

bool service::set_sci_mode(::bt_conn* conn, sci_mode mode)
{
    if (sci_attributes_.min_supported_conn_interval == 0)
    {
        return false;
    }
    auto it = std::ranges::find_if(sessions_, [&](const auto& s) { return s.conn == conn; });
    if (it == sessions_.end())
    {
        // no session yet, use a slot for this connection, without a session
        it = std::ranges::find_if(sessions_, [&](const auto& s) { return s.conn == nullptr; });
        if (it == sessions_.end())
        {
            LOG_ERR("no free conn_session slots");
            return false;
        }
        it->conn = conn;
    }

    auto params = std::find_if(sci_mode_params_.begin(), sci_mode_params_.end(),
                               [mode](const auto& p) { return p.mode == mode; });
    if (params == sci_mode_params_.end())
    {
        assert((mode == sci_mode::LOW_POWER) and "Missing mandatory SCI mode parameters");
        return false;
    }

    auto& sci_params = *params;
    if (auto ret = bt_conn_le_conn_rate_request(conn, &sci_params); ret != 0)
    {
        LOG_ERR("Failed to request connection rate change: %d", ret);
        return false;
    }

    it->pending_sci_mode_ = mode;
    return true;
}

void service::fetch_sci_attributes()
{
    if (sci_attributes_.min_supported_conn_interval != 0)
    {
        return;
    }
    // first time initialization, fetch and store the SCI information for all subsequent use
    // (retried on each connection until it succeeds)
    using attributes_type = decltype(sci_attributes_);
    constexpr size_t offset =
        offsetof(::bt_hci_op_le_read_min_supported_conn_interval, min_supported_conn_interval);
    // min_supported_conn_interval + num_groups, the response has the same layout
    constexpr size_t header_size = offsetof(attributes_type, groups);

    struct net_buf* rsp = nullptr;
    if (auto ret = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_MIN_SUPPORTED_CONN_INTERVAL, nullptr, &rsp);
        ret != 0)
    {
        // the response buffer is released by the stack on failure
        LOG_ERR("Failed to read min supported connection interval: %d", ret);
        return;
    }

    attributes_type attrs{};
    if (rsp->len >= (offset + header_size))
    {
        const uint8_t* data = rsp->data + offset;
        const size_t received_groups = (rsp->len - offset - header_size) / sizeof(sci_range);
        attrs.min_supported_conn_interval = data[0];
        attrs.num_groups = data[1];
        if (attrs.num_groups > received_groups)
        {
            LOG_ERR("Connection interval groups exceed the response: %u (received %u)",
                    attrs.num_groups, received_groups);
            attrs = {};
        }
        else if (attrs.num_groups > attrs.groups.size())
        {
            LOG_WRN("Supported connection interval groups exceeds storage: %u (max %u)",
                    attrs.num_groups, attrs.groups.size());
            attrs.num_groups = attrs.groups.size();
        }
        std::copy_n(data + header_size, attrs.num_groups * sizeof(sci_range),
                    c2usb::std_layout_cast<uint8_t*>(attrs.groups.data()));
    }
    else
    {
        LOG_ERR("Min supported connection interval response too short: %u", rsp->len);
    }
    net_buf_unref(rsp);

    // only publish complete information, a non-zero min_supported_conn_interval
    // marks the controller's SCI support
    sci_attributes_ = attrs;
}

void service::connection_rate_callback(::bt_conn* conn, uint8_t status,
                                       const ::bt_conn_le_conn_rate_changed* params)
{
    if (status != BT_HCI_ERR_SUCCESS)
    {
        return;
    }
    auto change_params = connection_rate_params{conn, params};
    for_each<const connection_rate_params, &service::connection_rate_changed>(&change_params);
}

void service::connection_rate_changed(const connection_rate_params* p)
{
    auto it = std::ranges::find_if(sessions_, [&](const auto& s) { return s.conn == p->conn; });
    if (it == sessions_.end())
    {
        return;
    }
    auto new_mode = it->pending_sci_mode_;
    it->pending_sci_mode_ = sci_mode::NONE;
    if (new_mode != sci_mode::NONE)
    {
        auto mode_params = std::find_if(sci_mode_params_.begin(), sci_mode_params_.end(),
                                        [new_mode](const auto& p) { return p.mode == new_mode; });
        if ((mode_params == sci_mode_params_.end()) or !mode_params->match(*p->params))
        {
            LOG_WRN("Connection %p rate change does not match requested SCI mode %u", p->conn,
                    uint8_t(new_mode));
            new_mode = sci_mode::NONE;
        }
    }
    if (new_mode == sci_mode::NONE)
    {
        // no pending SCI mode change request, find a matching mode
        auto matching_params =
            std::find_if(sci_mode_params_.begin(), sci_mode_params_.end(),
                         [in = p->params](const auto& p) { return p.match(*in); });
        new_mode =
            (matching_params != sci_mode_params_.end()) ? matching_params->mode : sci_mode::NONE;
    }

    if (new_mode != it->active_sci_mode_)
    {
        it->active_sci_mode_ = new_mode;
        LOG_INF("Connection %p SCI mode changed to %u", p->conn, uint8_t(new_mode));
        sci_mode_attr()->notify(
            std::span<const uint8_t>(c2usb::std_layout_cast<const uint8_t*>(&new_mode),
                                     sizeof(new_mode)),
            p->conn);
    }
}
#endif

void service::restore_session(::bt_conn* conn)
{
    // Zephyr restores the CCC values of bonded peers without calling cfg_write,
    // so a session needs to be started here, if the peer is subscribed to any input report.
    if ((get_session(conn) != nullptr) or
        (bt_conn_get_security(conn) < static_cast<bt_security_t>(security_level_)))
    {
        return;
    }
    if (find_input_report([conn](const gatt::attribute* attr)
                          { return bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY); }) ==
        nullptr)
    {
        return;
    }
    LOG_DBG("restoring session for subscribed peer");
    ensure_session(conn);
}

void service::connect_callback(::bt_conn* conn, uint8_t err)
{
#if CONFIG_C2USB_HOGP_SCI
    fetch_sci_attributes();
#endif
    if (err == 0)
    {
        for_each<::bt_conn, &service::restore_session>(conn);
    }
}

#if defined(CONFIG_BT_SMP)
void service::security_changed_callback(::bt_conn* conn, bt_security_t level, bt_security_err err)
{
    if (err == BT_SECURITY_ERR_SUCCESS)
    {
        for_each<::bt_conn, &service::restore_session>(conn);
    }
}
#endif

void service::disconnected(::bt_conn* conn)
{
    auto it = std::ranges::find_if(sessions_, [&](const auto& s) { return s.conn == conn; });
    if (it != sessions_.end())
    {
        transport::stop(app_, it->session);
        *it = {}; // reset conn_session, setting session and conn to nullptr
    }
}

void service::disconnect_callback(::bt_conn* conn, uint8_t reason)
{
    for_each<::bt_conn, &service::disconnected>(conn);
}

} // namespace bluetooth::hid_over_gatt

BT_CONN_CB_DEFINE(hid_over_gatt_conn_callbacks) = {
    .connected = &bluetooth::hid_over_gatt::service::connect_callback,
    .disconnected = &bluetooth::hid_over_gatt::service::disconnect_callback,
#if defined(CONFIG_BT_SMP)
    .security_changed = &bluetooth::hid_over_gatt::service::security_changed_callback,
#endif
#if CONFIG_C2USB_HOGP_SCI
    .conn_rate_changed = &bluetooth::hid_over_gatt::service::connection_rate_callback,
#endif
};
