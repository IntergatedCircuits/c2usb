// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstdio>
#include <cstring>
#include <optional>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#if CONFIG_BT
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/settings/settings.h>
#endif

#include "../../iolib.hpp"
#include "host_tester_keyboard.hpp"
#include "testcases.hpp"
#if CONFIG_BT
#include <bluetooth/advertise.hpp>
#include <bluetooth/hid_over_gatt.hpp>
#endif
#include <usb/df/class/hid.hpp>
#include <usb/df/config_factory.hpp>
#include <usb/df/device.hpp>
#include <usb/df/vendor/zephyr/udc_mac.hpp>
#include <zephyr/message_queue.hpp>
#include <zephyr/thread.hpp>
#include <zephyr/tick_timer.hpp>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

using namespace std::chrono_literals;
using namespace zephyr;
using hid::page::keyboard_keypad;

enum class transport_mode : uint8_t
{
    NONE,
    USB,
    BLE,
};

static constexpr uint8_t WAITING_LED = 0;
static constexpr auto REENUMERATION_GAP = 200ms;
static constexpr auto USB_SESSION_TIMEOUT = 5s;
static constexpr auto KEY_HOLD = 200ms;
// Linux drops the input reports in the first 50 ms after opening the device,
// which it may do after its first LED report, e.g. over USB/IP
static constexpr auto HOST_SETTLE_TIME = 300ms;
static constexpr auto KEY_SEND_TIMEOUT = 1s;
static constexpr auto LED_REPORT_TIMEOUT = 2s;
static constexpr std::size_t CAPS_LOCK_TAPS = 2;
static_assert(hid::matches<host_tester_keyboard::input_report>(REPORT_DESCRIPTOR));
static_assert(hid::matches<host_tester_keyboard::output_report>(REPORT_DESCRIPTOR));

#if CONFIG_HID_HOST_TESTER_MAC_KEYBOARD_ANSI
static constexpr std::array MAC_LAYOUT_KEYS{keyboard_keypad::KEYBOARD_Z,
                                            keyboard_keypad::KEYBOARD_FORWARDSLASH_QUESTIONMARK};
#elif CONFIG_HID_HOST_TESTER_MAC_KEYBOARD_ISO
static constexpr std::array MAC_LAYOUT_KEYS{keyboard_keypad::KEYBOARD_NON_US_BACKSLASH_PIPE,
                                            keyboard_keypad::KEYBOARD_FORWARDSLASH_QUESTIONMARK};
#elif CONFIG_HID_HOST_TESTER_MAC_KEYBOARD_JIS
static constexpr std::array MAC_LAYOUT_KEYS{keyboard_keypad::KEYBOARD_Z,
                                            keyboard_keypad::KEYBOARD_INTERNATIONAL1};
#else
static constexpr std::array<keyboard_keypad, 0> MAC_LAYOUT_KEYS{};
#endif
static constexpr auto MAC_LAYOUT_PROMPT_GAP = 1s;
// the JIS key is outside of the key range of the HID standard's example descriptor
static constexpr std::size_t MAC_LAYOUT_TESTCASE =
    IS_ENABLED(CONFIG_HID_HOST_TESTER_MAC_KEYBOARD_JIS) ? 1 : 0;
static_assert(!IS_ENABLED(CONFIG_HID_HOST_TESTER_MAC_KEYBOARD_JIS) or
              std::ranges::equal(TESTCASES[MAC_LAYOUT_TESTCASE].protocol.descriptor.to_span(),
                                 REPORT_DESCRIPTOR));

static std::atomic<transport_mode> requested_transport{transport_mode::USB};
static std::atomic<transport_mode> active_transport{transport_mode::NONE};
static std::atomic_bool restart_requested{};
static std::atomic_bool usb_configured{};
static zephyr::thread* main_thread{};
static std::bitset<TESTCASE_COUNT> test_results{};
static std::size_t testcase_index{};
static std::size_t testcases_run{};
static bool mac_layout_identified{};
static uint32_t current_session_generation{};

static void wake_main_thread()
{
    if (main_thread != nullptr)
    {
        main_thread->wakeup();
    }
}

template <class Rep, class Period>
static tick_timer::time_point deadline_after(const std::chrono::duration<Rep, Period>& timeout)
{
    return tick_timer::now() + std::chrono::ceil<tick_timer::duration>(timeout);
}

static bool expired(const tick_timer::time_point& deadline)
{
    return tick_timer::now() >= deadline;
}

/// @brief  Sleep for the full duration, even when the thread is woken up early.
template <class Rep, class Period>
static void delay(const std::chrono::duration<Rep, Period>& duration)
{
    const auto deadline = deadline_after(duration);
    while (!expired(deadline))
    {
        this_thread::sleep_until(deadline);
    }
}

auto& input_msgq()
{
    static message_queue_instance<input_event, 4> msgq;
    return msgq;
}

static void input_cb(input_event* evt, void*)
{
    input_msgq().post(*evt);
    wake_main_thread();
}

INPUT_CALLBACK_DEFINE(nullptr, input_cb, nullptr);

#if CONFIG_HWINFO
static uint8_t serial_number[CONFIG_HWINFO_DEVICE_ID_LENGTH]{};
#endif
constexpr usb::product_info product_info{CONFIG_DEMO_MANUFACTURER_ID,
                                         CONFIG_DEMO_MANUFACTURER,
                                         CONFIG_DEMO_PRODUCT_ID,
                                         CONFIG_DEMO_PRODUCT,
                                         usb::version("1.0")
#if CONFIG_HWINFO
                                             ,
                                         serial_number
#endif
};

static void usb_power_event(usb::df::device& dev, usb::df::device::event ev)
{
    if (ev == usb::df::device::event::CONFIGURATION_CHANGE)
    {
        usb_configured = dev.configured();
        LOG_DBG("USB configured: %u, speed: %s", unsigned(dev.configured()),
                magic_enum::enum_name(dev.bus_speed()).data());
    }
    wake_main_thread();
}

auto& device()
{
    static usb::df::zephyr::udc_mac mac{DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), 400};
    static usb::df::device_instance<mac.supported_speeds()> device{
        mac, product_info, usb::df::device::power_event_delegate::create<usb_power_event>()};
    return device;
}

static usb::df::hid::function& usb_hid_function()
{
    static usb::df::hid::function function{host_tester_keyboard::instance(), "keyboard",
                                           usb::hid::boot_protocol_mode::KEYBOARD};
    return function;
}

static void configure_usb()
{
    using namespace usb::df::config;

    const auto make = [](usb::speed speed)
    {
        return make_config(
            header(power::bus(200, remote_wakeup), magic_enum::enum_name(speed).data()),
            usb_hid_function().config_entry(speed, usb::endpoint::address(0x81), 1,
                                            usb::endpoint::address(0x01), 1));
    };
    // the device only keeps a view of the configuration, it must outlive the device's use
    constexpr auto speeds = usb::df::zephyr::udc_mac::supported_speeds();
    static std::array<decltype(make(speeds.max)), speeds.count()> config_store{};

    for (auto speed : speeds)
    {
        config_store[speeds.offset(speed)] = make(speed);
        device().set_config_for_speed(config_store[speeds.offset(speed)], speed);
    }
}

#if CONFIG_BT
static constexpr uint8_t ADVERTISING_LED = 1;
static constexpr auto BLE_SESSION_TIMEOUT = 15s;
static constexpr uint8_t BLE_TEST_IDENTITY = 1;
static_assert(BLE_TEST_IDENTITY < CONFIG_BT_ID_MAX);
static std::atomic_bool advertising{};
static std::atomic<::bt_conn*> ble_connection{};

static auto& hog_service()
{
    using namespace bluetooth::hid_over_gatt;

    using hogp_type =
        bluetooth::hid_over_gatt::service_instance<REPORT_DESCRIPTOR, hid::boot::mode::KEYBOARD>;
    static hogp_type hog{host_tester_keyboard::instance(), bluetooth::security::L2_UNAUTH_ENC};
    static const STRUCT_SECTION_ITERABLE(bt_gatt_service_static, hid_host_tester_hogp) =
        hog.static_service();
    return hog;
}

static c2usb::result start_advertising()
{
    static constexpr uint8_t adv_flags = BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR;
    static constexpr std::array<uint16_t, 1> adv_service_uuids{BT_UUID_HIDS_VAL};
    const auto ad_data = bluetooth::to_adv_data({
        bluetooth::ad_struct<BT_DATA_FLAGS, uint8_t>(adv_flags),
        bluetooth::ad_struct<BT_DATA_UUID16_ALL, uint16_t>(
            std::span<const uint16_t>{adv_service_uuids}),
    });
    const auto sd_data =
        bluetooth::to_adv_data({bluetooth::ad_struct<BT_DATA_NAME_COMPLETE>(bt_get_name())});

    auto adv = bluetooth::advertisement::connectable(30ms, 60ms);
    adv.id = BLE_TEST_IDENTITY;
    auto err = adv.start(ad_data, sd_data);
    if ((err == c2usb::result::ok) or (err == c2usb::result::connection_already_in_progress))
    {
        advertising = true;
        board_leds::set(ADVERTISING_LED, true);
        LOG_INF("BLE HID advertising");
    }
    else
    {
        advertising = false;
        LOG_ERR("BLE advertising failed: %d", err.to_int());
    }
    return err;
}

static bool renew_ble_identity()
{
    bt_addr_le_t addr{};
    if (auto err = bt_id_reset(BLE_TEST_IDENTITY, &addr, nullptr); err < 0)
    {
        LOG_ERR("BLE identity reset failed: %d", err);
        return false;
    }
    char addr_str[BT_ADDR_LE_STR_LEN];
    bt_addr_le_to_str(&addr, addr_str, sizeof(addr_str));
    LOG_INF("BLE identity: %s", addr_str);
    return true;
}

static void set_ble_testcase_name()
{
    std::array<char, CONFIG_BT_DEVICE_NAME_MAX + 1> name{};
    std::snprintf(name.data(), name.size(), "%s %u", CONFIG_BT_DEVICE_NAME,
                  unsigned(testcase_index + 1));
    if (auto err = bt_set_name(name.data()); err != 0)
    {
        LOG_WRN("BLE name update failed: %d", err);
    }
}

static void start_ble_testcase()
{
    set_ble_testcase_name();
    const bool identity_renewed = renew_ble_identity();
    active_transport = transport_mode::BLE;
    if (identity_renewed)
    {
        start_advertising();
    }
}

static void connected(::bt_conn* conn, uint8_t err)
{
    if (err != 0)
    {
        LOG_WRN("BLE connection failed: %s", bt_hci_err_to_str(err));
        wake_main_thread();
        return;
    }

    auto* expected = static_cast<::bt_conn*>(nullptr);
    auto* conn_ref = bt_conn_ref(conn);
    if (!ble_connection.compare_exchange_strong(expected, conn_ref))
    {
        bt_conn_unref(conn_ref);
        bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        return;
    }

    advertising = false;
    board_leds::set(ADVERTISING_LED, false);
    LOG_INF("BLE host connected");
    wake_main_thread();
}

static void disconnected(::bt_conn* conn, uint8_t reason)
{
    auto* expected = conn;
    if (ble_connection.compare_exchange_strong(expected, nullptr))
    {
        bt_conn_unref(conn);
    }

    LOG_INF("BLE host disconnected: 0x%02x", reason);
    wake_main_thread();
}

static void recycled()
{
    if ((active_transport == transport_mode::BLE) and (ble_connection == nullptr) and !advertising)
    {
        start_advertising();
    }
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
    .connected = connected,
    .disconnected = disconnected,
    .recycled = recycled,
};

static bool init_ble()
{
    hog_service();
    if (auto err = bt_enable(nullptr); err)
    {
        LOG_ERR("Bluetooth init failed: %d", err);
        return false;
    }
    if (IS_ENABLED(CONFIG_SETTINGS))
    {
        settings_load();
    }
    size_t id_count{};
    bt_id_get(nullptr, &id_count);
    if (id_count <= BLE_TEST_IDENTITY)
    {
        if (auto id = bt_id_create(nullptr, nullptr); id != BLE_TEST_IDENTITY)
        {
            LOG_ERR("BLE test identity creation failed: %d", id);
            return false;
        }
    }
    return true;
}
#endif // CONFIG_BT

static void stop_ble()
{
#if CONFIG_BT
    if (advertising.exchange(false))
    {
        bluetooth::advertisement::stop();
    }
    board_leds::set(ADVERTISING_LED, false);

    if (auto* conn = ble_connection.load(); conn != nullptr)
    {
        if (auto err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
            (err != 0) and (err != -ENOTCONN))
        {
            LOG_WRN("BLE disconnect failed: %d", err);
        }
        while (ble_connection != nullptr)
        {
            this_thread::sleep_for(50ms);
        }
    }
#endif
}

static void request_transport(transport_mode mode)
{
    requested_transport = mode;
    restart_requested = true;
    wake_main_thread();
}

static int cmd_tester_transport(const ::shell* sh, [[maybe_unused]] size_t argc, char* argv[])
{
    if (std::strcmp(argv[1], "usb") == 0)
    {
        request_transport(transport_mode::USB);
    }
#if CONFIG_BT
    else if (std::strcmp(argv[1], "ble") == 0)
    {
        request_transport(transport_mode::BLE);
    }
#endif
    else
    {
        shell_error(sh, IS_ENABLED(CONFIG_BT) ? "Expected usb or ble" : "Expected usb");
        return -EINVAL;
    }
    shell_print(sh, "Restarting HID compatibility tests over %s", argv[1]);
    return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_tester,
                               SHELL_CMD_ARG(transport, NULL,
                                             IS_ENABLED(CONFIG_BT)
                                                 ? "Run the test matrix over usb or ble"
                                                 : "Run the test matrix over usb",
                                             cmd_tester_transport, 2, 0),
                               SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(tester, &sub_tester, "HID host tester", NULL);

static bool transport_change_pending()
{
    return restart_requested or (requested_transport != active_transport);
}

static void log_testcase_start(std::size_t index)
{
    LOG_INF("Test %u/%u started: %s", unsigned(index + 1), unsigned(TESTCASE_COUNT),
            testcases()[index].description);
}

static void switch_transport(transport_mode mode)
{
    active_transport = transport_mode::NONE;
    stop_ble();
    if (device().is_open())
    {
        device().close();
        delay(REENUMERATION_GAP);
    }

    testcase_index = 0;
    testcases_run = 0;
    test_results.reset();
    mac_layout_identified = false;
    host_tester_keyboard::instance().set_report_protocol(testcases()[testcase_index].protocol);

    LOG_INF("Starting HID compatibility tests over %s",
            mode == transport_mode::USB ? "USB" : "BLE");
    log_testcase_start(testcase_index);
    if (mode == transport_mode::USB)
    {
        active_transport = mode;
        usb_configured = false;
        device().open();
    }
#if CONFIG_BT
    else
    {
        start_ble_testcase();
    }
#endif
}

static void start_testcase(std::size_t index)
{
    if (active_transport == transport_mode::USB)
    {
        if (device().is_open())
        {
            device().close();
            delay(REENUMERATION_GAP);
        }
        if (transport_change_pending())
        {
            return;
        }
        log_testcase_start(index);
        usb_configured = false;
        host_tester_keyboard::instance().set_report_protocol(testcases()[index].protocol);
        device().open();
        return;
    }

#if CONFIG_BT
    active_transport = transport_mode::NONE;
    stop_ble();
    if (restart_requested or (requested_transport != transport_mode::BLE))
    {
        return;
    }
    log_testcase_start(index);
    host_tester_keyboard::instance().set_report_protocol(testcases()[index].protocol);
    start_ble_testcase();
#endif
}

static host_tester_keyboard::session* selected_session()
{
    auto& controller = host_tester_keyboard::instance();
    if (active_transport == transport_mode::USB)
    {
        return controller.session_at(controller.usb_session_index());
    }
    if (active_transport == transport_mode::BLE)
    {
        for (std::size_t index = 0; index < host_tester_keyboard::ble_session_count; ++index)
        {
            if (auto* sess = controller.session_at(index); sess != nullptr)
            {
                return sess;
            }
        }
    }
    return nullptr;
}

static bool is_current_session(const host_tester_keyboard::session& sess)
{
    return (selected_session() == &sess) and (sess.generation() == current_session_generation);
}

static void handle_input(const input_event& event)
{
#if CONFIG_BT
    if ((event.code == INPUT_KEY_0) and event.value)
    {
        auto mode = requested_transport.load();
        request_transport(mode == transport_mode::USB ? transport_mode::BLE : transport_mode::USB);
    }
#endif
}

static void poll_input()
{
    if (auto event = input_msgq().try_get_for(100ms); event.has_value())
    {
        handle_input(event.value());
    }
}

static bool host_link_up()
{
    switch (active_transport.load())
    {
    case transport_mode::USB:
        return usb_configured;
#if CONFIG_BT
    case transport_mode::BLE:
        return ble_connection != nullptr;
#endif
    default:
        return false;
    }
}

static std::chrono::milliseconds session_timeout()
{
#if CONFIG_BT
    if (active_transport == transport_mode::BLE)
    {
        return BLE_SESSION_TIMEOUT;
    }
#endif
    return USB_SESSION_TIMEOUT;
}

/// @brief  Whether a host can be reached: VBUS is present on USB, a host is connected on BLE.
///         Getting there needs a cable or a user action, so it isn't timed.
static bool host_present()
{
    switch (active_transport.load())
    {
    case transport_mode::USB:
        return device().power_state() != usb::power::state::L3_OFF;
#if CONFIG_BT
    case transport_mode::BLE:
        return ble_connection != nullptr;
#endif
    default:
        return false;
    }
}

enum class session_wait_stage : uint8_t
{
    NO_HOST,
    LINK,
    SESSION,
};

/// @brief  Wait for the host to open a HID session of the current testcase.
/// @param  failure: set to the reason when the host is present, but doesn't get to the session
///         in time, left nullptr when the wait is aborted by a transport change
/// @return The session, or nullptr on failure or abort.
static host_tester_keyboard::session* wait_for_session(const char*& failure)
{
    failure = nullptr;
    std::optional<session_wait_stage> stage{};
    tick_timer::time_point deadline{};
    while (!transport_change_pending())
    {
        session_wait_stage current;
        if (!host_present())
        {
            current = session_wait_stage::NO_HOST;
        }
        else if (!host_link_up())
        {
            current = session_wait_stage::LINK;
        }
        else if (auto* sess = selected_session(); sess != nullptr)
        {
            current_session_generation = sess->generation();
            return sess;
        }
        else
        {
            current = session_wait_stage::SESSION;
        }

        if (current != stage)
        {
            // each stage gets the full timeout, and falling back restarts it
            stage = current;
            deadline = deadline_after(session_timeout());
            if (current == session_wait_stage::NO_HOST)
            {
                LOG_INF("Waiting for %s", active_transport == transport_mode::USB
                                              ? "USB host (VBUS)"
                                              : "BLE host to connect");
            }
        }
        else if ((current != session_wait_stage::NO_HOST) and expired(deadline))
        {
            failure = (current == session_wait_stage::LINK) ? "host did not configure the device"
                                                            : "host started no HID session";
            return nullptr;
        }
        poll_input();
    }
    return nullptr;
}

static c2usb::result send_key_state(host_tester_keyboard::session& sess, keyboard_keypad key,
                                    bool pressed)
{
    const auto deadline = deadline_after(KEY_SEND_TIMEOUT);
    while (true)
    {
        if (!is_current_session(sess))
        {
            return c2usb::result::connection_reset;
        }
        auto result = host_tester_keyboard::instance().send_key(sess, key, pressed);
        if (((result != c2usb::result::device_or_resource_busy) and
             (result != c2usb::result::not_connected)) or
            expired(deadline) or transport_change_pending())
        {
            return result;
        }
        delay(10ms);
    }
}

static c2usb::result tap_key(host_tester_keyboard::session& sess, keyboard_keypad key)
{
    if (auto result = send_key_state(sess, key, true); result != c2usb::result::ok)
    {
        LOG_ERR("Key 0x%02x press not sent: %d", unsigned(key), result.to_int());
        return result;
    }
    delay(KEY_HOLD);
    if (auto result = send_key_state(sess, key, false); result != c2usb::result::ok)
    {
        LOG_ERR("Key 0x%02x release not sent: %d, the host may see it stuck", unsigned(key),
                result.to_int());
    }
    // the release is only queued, give the host time to read it before the next step
    delay(KEY_HOLD);
    return c2usb::result::ok;
}

static bool needs_mac_layout_identification(const host_tester_keyboard::session& sess)
{
    return !MAC_LAYOUT_KEYS.empty() and (sess.get_idle() != 0) and !mac_layout_identified and
           (testcase_index == MAC_LAYOUT_TESTCASE);
}

static bool send_mac_layout_keys(host_tester_keyboard::session& sess)
{
    for (std::size_t i = 0; i < MAC_LAYOUT_KEYS.size(); ++i)
    {
        if (i > 0)
        {
            delay(MAC_LAYOUT_PROMPT_GAP);
        }
        if (tap_key(sess, MAC_LAYOUT_KEYS[i]) != c2usb::result::ok)
        {
            return false;
        }
    }
    return true;
}

static bool wait_for_mac_activation(host_tester_keyboard::session& sess)
{
    LOG_INF("macOS-style idle rate detected. Press INPUT_KEY_1 to answer the Keyboard Setup "
            "Assistant.");
    board_leds::set(WAITING_LED, true);
    while (!transport_change_pending())
    {
        if (auto event = input_msgq().try_get_for(100ms); event.has_value())
        {
            handle_input(event.value());
            if ((event->code == INPUT_KEY_1) and event->value)
            {
                if (!is_current_session(sess))
                {
                    break;
                }
                if (!send_mac_layout_keys(sess))
                {
                    LOG_WRN("Press INPUT_KEY_1 again to retry");
                    continue;
                }
                board_leds::set(WAITING_LED, false);
                return true;
            }
        }
    }
    board_leds::set(WAITING_LED, false);
    return false;
}

static bool wait_for_initial_output_report(host_tester_keyboard::session& sess)
{
    const auto deadline = deadline_after(LED_REPORT_TIMEOUT);
    while (!expired(deadline) and !transport_change_pending())
    {
        if (!is_current_session(sess))
        {
            return false;
        }
        if (sess.has_output_report())
        {
            return true;
        }
        poll_input();
    }
    if (transport_change_pending() or !is_current_session(sess))
    {
        return false;
    }
    LOG_WRN("No initial LED report from host");
    return true;
}

/// @brief  Wait for a new LED report, with a Caps Lock state different from the previous one,
///         if that is known.
/// @return The new Caps Lock state, or nothing if no such report arrived in time.
static std::optional<bool> wait_for_caps_lock_change(host_tester_keyboard::session& sess,
                                                     size_t baseline_report_count,
                                                     std::optional<bool> previous_state)
{
    const auto deadline = deadline_after(LED_REPORT_TIMEOUT);
    while (!expired(deadline) and !transport_change_pending())
    {
        if (!is_current_session(sess))
        {
            return std::nullopt;
        }
        if ((sess.output_report_count() > baseline_report_count) and
            (!previous_state.has_value() or (sess.caps_lock_state() != *previous_state)))
        {
            return sess.caps_lock_state();
        }
        poll_input();
    }
    return std::nullopt;
}

struct caps_lock_test_result
{
    c2usb::result send_result{c2usb::result::ok};
    std::size_t confirmed_taps{};

    [[nodiscard]] bool passed() const { return confirmed_taps == CAPS_LOCK_TAPS; }
};

/// @brief  Tap Caps Lock repeatedly, and expect the host to toggle the Caps Lock LED each time.
///         Without an initial LED report, the first tap only establishes the LED state.
static caps_lock_test_result run_caps_lock_test(host_tester_keyboard::session& sess)
{
    caps_lock_test_result result{};
    while (result.confirmed_taps < CAPS_LOCK_TAPS)
    {
        LOG_DBG("Sending Caps Lock tap %u/%u", unsigned(result.confirmed_taps + 1),
                unsigned(CAPS_LOCK_TAPS));
        delay((result.confirmed_taps == 0) ? HOST_SETTLE_TIME : 50ms);
        // the host may change the LED state on its own until the tap,
        // e.g. when a previous testcase left Caps Lock on
        const auto baseline_report_count = sess.output_report_count();
        auto led_state = sess.has_output_report() ? std::optional<bool>(sess.caps_lock_state())
                                                  : std::nullopt;
        result.send_result = tap_key(sess, keyboard_keypad::KEYBOARD_CAPS_LOCK);
        if (result.send_result != c2usb::result::ok)
        {
            break;
        }
        led_state = wait_for_caps_lock_change(sess, baseline_report_count, led_state);
        if (!led_state.has_value())
        {
            break;
        }
        ++result.confirmed_taps;
    }
    return result;
}

static void advance_testcase(bool boot_protocol)
{
    ++testcases_run;
    if (boot_protocol)
    {
        testcase_index = TESTCASE_COUNT;
        LOG_INF("Host selected boot protocol; stopping after this test");
    }
    else
    {
        ++testcase_index;
    }

    if (testcase_index < TESTCASE_COUNT)
    {
        start_testcase(testcase_index);
    }
    else
    {
        LOG_INF("Test run complete: %u/%u passed", unsigned(test_results.count()),
                unsigned(testcases_run));
    }
}

static void log_testcase_result(const caps_lock_test_result& result,
                                const tick_timer::time_point& start_time)
{
    const auto number = unsigned(testcase_index + 1);
    const auto* description = testcases()[testcase_index].description;
    if (result.passed())
    {
        LOG_INF("Test %u/%u passed: %s (%u ms)", number, unsigned(TESTCASE_COUNT), description,
                unsigned(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         tick_timer::now() - start_time)
                                         .count()));
    }
    else if (result.send_result != c2usb::result::ok)
    {
        LOG_ERR("Test %u/%u failed: %s (input report not sent: %d)", number,
                unsigned(TESTCASE_COUNT), description, result.send_result.to_int());
    }
    else
    {
        LOG_ERR("Test %u/%u failed: %s (LED toggled %u/%u times)", number, unsigned(TESTCASE_COUNT),
                description, unsigned(result.confirmed_taps), unsigned(CAPS_LOCK_TAPS));
    }
}

int main(void)
{
    main_thread = zephyr::thread::current();
    auto& controller = host_tester_keyboard::instance();
    controller.set_report_protocol(testcases()[0].protocol);
    controller.set_out_report_callback(
        [](const host_tester_keyboard::session& session,
           const host_tester_keyboard::output_report& report)
        {
            LOG_INF("session %u: LED bits %u",
                    unsigned(host_tester_keyboard::instance().session_index(session)),
                    report.leds.raw()[0]);
            wake_main_thread();
        });

#if CONFIG_HWINFO
    hwinfo_get_device_id(serial_number, sizeof(serial_number));
#endif

    configure_usb();
#if CONFIG_BT
    if (!init_ble())
    {
        return 0;
    }
#endif

    switch_transport(transport_mode::USB);

    while (true)
    {
        if (restart_requested.exchange(false) or (requested_transport != active_transport))
        {
            switch_transport(requested_transport.load());
            continue;
        }

        if (testcase_index >= TESTCASE_COUNT)
        {
            this_thread::sleep_for(100ms);
            continue;
        }

        const char* failure{};
        auto* sess = wait_for_session(failure);
        if (sess == nullptr)
        {
            if (failure != nullptr)
            {
                LOG_ERR("Test %u/%u failed: %s (%s)", unsigned(testcase_index + 1),
                        unsigned(TESTCASE_COUNT), testcases()[testcase_index].description,
                        failure);
                advance_testcase(false);
            }
            continue;
        }

        LOG_DBG("Test %u/%u: host HID session open (%s protocol)", unsigned(testcase_index + 1),
                unsigned(TESTCASE_COUNT),
                sess->protocol() == hid::protocol::BOOT ? "boot" : "report");
        if (!wait_for_initial_output_report(*sess))
        {
            continue;
        }

        if (needs_mac_layout_identification(*sess))
        {
            if (!wait_for_mac_activation(*sess))
            {
                continue;
            }
            mac_layout_identified = true;
        }

        const auto start_time = tick_timer::now();
        const auto result = run_caps_lock_test(*sess);
        if (transport_change_pending())
        {
            continue;
        }
        if (result.passed())
        {
            test_results.set(testcase_index);
        }
        log_testcase_result(result, start_time);

        advance_testcase(sess->protocol() == hid::protocol::BOOT);
    }
}
