// Tests the device power state machine as udc_mac drives it: attach and detach, bus reset,
// suspend and resume, VBUS loss and return, remote wakeup permission, and the bus events that
// arrive while the c2usb thread is busy, which udc_mac coalesces.
//
// The virtual host controller reports its enabling to the device as VBUS_READY, its disabling as
// VBUS_REMOVED. Every callback that the device and its function receive is recorded, in order,
// so the tests check the exact sequence, and that it's complete when a blocking call returns.
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/ztest.h>

extern "C"
{
#include <zephyr/drivers/usb/udc.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

#include <usb/df/config_factory.hpp>
#include <usb/df/device.hpp>
#include <usb/df/function.hpp>
#include <usb/df/message.hpp>
#include <usb/df/vendor/zephyr/udc_mac.hpp>
#include <usb/product_info.hpp>
#include <usb/standard/descriptors.hpp>
#include <usb/standard/requests.hpp>
#include <usb_host.hpp>
#include <zephyr/semaphore.hpp>
#include <zephyr/thread.hpp>

LOG_MODULE_REGISTER(c2usb_usb_power_virtual, LOG_LEVEL_DBG);

using namespace zephyr;
using namespace std::chrono_literals;
using usb::power::state;
using device_event = usb::df::device::event;

namespace
{
constexpr usb::product_info PRODUCT_INFO{0x2fe3, "C2USB", 0x1204, "C2USB Power Test",
                                         usb::version("1.0")};
constexpr usb::endpoint::address BULK_OUT{0x01};
constexpr usb::endpoint::address BULK_IN{0x81};
constexpr unsigned MAX_POWER_MA = 250;
constexpr uint8_t VENDOR_RUN_OPS = 1;

const ::device* const udc_dev = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));

const int16_t CANCELLED = int16_t(usb::result(std::errc::operation_canceled).to_int());

// --- the record of callbacks -----------------------------------------------------------------

enum class kind : uint8_t
{
    EVENT,    // the device's power event delegate
    ENABLE,   // function enabled (configured)
    DISABLE,  // function disabled (deconfigured)
    FN_POWER, // function power state change
    EP_IN,    // IN transfer completion
    EP_OUT,   // OUT transfer completion
};

struct record
{
    kind k{};
    uint8_t flags{};      // EVENT: device::event bits; FN_POWER: remote wakeup allowed
    state power{};        // EVENT, FN_POWER: the power state
    bool configured{};    // EVENT: configured at the time of the event
    int16_t result{};     // EP_*: transfer result
    uint16_t size{};      // EP_*: transfer size
    std::array<char, 8> data{};
};

K_MSGQ_DEFINE(records, sizeof(record), 32, alignof(record));

void put(const record& r)
{
    if (k_msgq_put(&records, &r, K_NO_WAIT) != 0)
    {
        LOG_ERR("record queue is full");
    }
}

constexpr uint8_t POWER_EV = uint8_t(device_event::POWER_STATE_CHANGE);
constexpr uint8_t CONFIG_EV = uint8_t(device_event::CONFIGURATION_CHANGE);

/// @brief The records, in order, as collected by @ref collect().
struct record_log
{
    std::array<record, 32> items{};
    size_t size{};

    [[nodiscard]] size_t count(kind k) const
    {
        return std::ranges::count_if(std::span(items.data(), size),
                                     [k](const record& r) { return r.k == k; });
    }
    [[nodiscard]] const record& at(size_t i) const
    {
        zassert_true(i < size, "Only %u records, expected #%u", unsigned(size), unsigned(i));
        return items[i];
    }
    void dump() const
    {
        for (size_t i = 0; i < size; ++i)
        {
            const auto& r = items[i];
            LOG_INF("#%u kind=%u flags=%u power=%u configured=%u result=%d size=%u", unsigned(i),
                    unsigned(r.k), r.flags, unsigned(r.power), r.configured, r.result, r.size);
        }
    }
};

/// @brief Collects the records until none arrives for the quiet time.
record_log collect(std::chrono::milliseconds quiet = 100ms)
{
    record_log l;
    record r;
    while ((l.size < l.items.size()) and
           (k_msgq_get(&records, &r, K_MSEC(quiet.count())) == 0))
    {
        l.items[l.size++] = r;
    }
    l.dump();
    return l;
}

/// @brief Takes the records that are already there, without waiting.
record_log collect_now()
{
    return collect(0ms);
}

void expect_event(const record_log& l, size_t i, uint8_t flags, state power, bool configured)
{
    const auto& r = l.at(i);
    zassert_equal(r.k, kind::EVENT, "#%u: kind %u, expected a device event", unsigned(i),
                  unsigned(r.k));
    zassert_equal(r.flags, flags, "#%u: event flags %u, expected %u", unsigned(i), r.flags, flags);
    zassert_equal(r.power, power, "#%u: power state %u, expected %u", unsigned(i),
                  unsigned(r.power), unsigned(power));
    zassert_equal(r.configured, configured, "#%u: configured %u, expected %u", unsigned(i),
                  r.configured, configured);
}

void expect_kind(const record_log& l, size_t i, kind k)
{
    zassert_equal(l.at(i).k, k, "#%u: kind %u, expected %u", unsigned(i), unsigned(l.at(i).k),
                  unsigned(k));
}

void expect_fn_power(const record_log& l, size_t i, state power, bool remote_wakeup)
{
    expect_kind(l, i, kind::FN_POWER);
    zassert_equal(l.at(i).power, power, "#%u: function power state %u, expected %u", unsigned(i),
                  unsigned(l.at(i).power), unsigned(power));
    zassert_equal(l.at(i).flags, remote_wakeup, "#%u: function remote wakeup %u, expected %u",
                  unsigned(i), l.at(i).flags, remote_wakeup);
}

void expect_cancelled(const record_log& l, size_t i, kind k)
{
    expect_kind(l, i, k);
    zassert_equal(l.at(i).result, CANCELLED, "#%u: transfer result %d, expected cancelled",
                  unsigned(i), l.at(i).result);
}

void expect_size(const record_log& l, size_t size)
{
    zassert_equal(l.size, size, "%u records, expected %u", unsigned(l.size), unsigned(size));
}

// --- the test function -----------------------------------------------------------------------

/// @brief Vendor function with a bulk OUT and a bulk IN endpoint. It keeps a receive pending
///        while configured, and records its callbacks.
class power_test_function : public usb::df::named_function
{
  public:
    power_test_function()
        : named_function("power-test")
    {}

    [[nodiscard]] usb::df::config::elements<3> config_entry(const usb::df::config::endpoint& out_ep,
                                                            const usb::df::config::endpoint& in_ep)
    {
        return usb::df::config::to_elements({usb::df::config::interface{*this}, out_ep, in_ep});
    }
    [[nodiscard]] usb::df::config::elements<3> config_entry(usb::speed speed)
    {
        return config_entry(usb::df::config::endpoint::bulk(BULK_OUT, speed),
                            usb::df::config::endpoint::bulk(BULK_IN, speed));
    }

    /// @brief Sends from the calling thread, as applications do.
    usb::result send(std::string_view text)
    {
        return send_ep(ephs_[1], std::span<const uint8_t>(
                                     reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    }

    /// @brief The next successful IN completion blocks the c2usb thread until @ref unblock().
    void block_next_in_completion() { block_in_ = true; }
    bool wait_blocked() { return blocked_.try_acquire_for(1s); }
    void unblock() { gate_.release(); }

  private:
    void describe_config(const usb::df::config::interface& iface, uint8_t if_index,
                         usb::df::buffer& buffer) const override
    {
        auto* iface_desc = buffer.allocate<usb::standard::descriptor::interface>();
        iface_desc->bInterfaceNumber = if_index;
        iface_desc->bInterfaceClass = 0xff;
        iface_desc->iInterface = name_istring();
        iface_desc->bNumEndpoints = describe_endpoints(iface, buffer);
    }

    void enable(const usb::df::config::interface& iface, [[maybe_unused]] uint8_t alt_sel) override
    {
        put({.k = kind::ENABLE});
        open_eps(iface.endpoints(), ephs_);
        [[maybe_unused]] auto ret = receive_ep(ephs_[0], rx_);
        assert(ret == usb::result::ok);
    }

    void disable([[maybe_unused]] const usb::df::config::interface& iface) override
    {
        put({.k = kind::DISABLE});
        close_eps(ephs_);
    }

    void power_state_change(state new_state, bool remote_wake) override
    {
        put({.k = kind::FN_POWER, .flags = remote_wake, .power = new_state});
    }

    void control_setup_request(usb::df::message& msg,
                               [[maybe_unused]] const usb::df::config::interface& iface) override
    {
        // the reply only tells the host that the transfers before it are processed
        const auto& req = msg.request();
        if ((req.type() != usb::control::request::type::VENDOR) or (req.code() != VENDOR_RUN_OPS))
        {
            return msg.reject();
        }
        return msg.send_value(uint8_t(0));
    }

    void ep_callback(const usb::df::transfer& xfer) override
    {
        const bool in = xfer.endpoint() == ephs_[1];
        record r{.k = in ? kind::EP_IN : kind::EP_OUT,
                 .result = int16_t(xfer.get_result().to_int()),
                 .size = xfer.size()};
        std::memcpy(r.data.data(), xfer.data(), std::min<size_t>(xfer.size(), r.data.size()));
        put(r);

        if (in and xfer.success() and block_in_.exchange(false))
        {
            blocked_.release();
            std::ignore = gate_.try_acquire_for(5s);
        }
    }

    std::array<usb::df::ep_handle, 2> ephs_{};
    std::array<uint8_t, 512> rx_{};
    std::atomic<bool> block_in_{};
    zephyr::binary_semaphore blocked_{0};
    zephyr::binary_semaphore gate_{0};
};

power_test_function& test_function()
{
    static power_test_function fn;
    return fn;
}

template <usb::speed SPEED>
const auto& test_config()
{
    static const auto config = usb::df::config::make_config(
        usb::df::config::header(
            usb::df::config::power::bus(MAX_POWER_MA, usb::df::config::remote_wakeup_tag(true)),
            "power-test"),
        test_function().config_entry(SPEED));
    return config;
}

usb::df::zephyr::udc_mac& usb_mac()
{
    static usb::df::zephyr::udc_mac mac{udc_dev, 512};
    return mac;
}

using device_type = usb::df::device_instance<usb::speeds(usb::speed::FULL, usb::speed::HIGH)>;

std::optional<device_type>& test_device()
{
    static std::optional<device_type> dev;
    return dev;
}

device_type& dev()
{
    return *test_device();
}

void power_event_handler(usb::df::device& d, device_event ev)
{
    put({.k = kind::EVENT, .flags = uint8_t(ev), .power = d.power_state(),
         .configured = d.configured()});
}

void create_device()
{
    auto& d =
        test_device().emplace(usb_mac(), PRODUCT_INFO,
                              usb::df::device::power_event_delegate::create<power_event_handler>());
    d.set_config_for_speed(test_config<usb::speed::FULL>(), usb::speed::FULL);
    if constexpr (usb::df::zephyr::udc_mac::supported_speeds().includes(usb::speed::HIGH))
    {
        d.set_config_for_speed(test_config<usb::speed::HIGH>(), usb::speed::HIGH);
    }
}

// --- the host side -----------------------------------------------------------------------------

usb::test::device* host_device{};
bool vbus_on = true;

void vbus(bool on)
{
    zassert_equal(usb::test::host::vbus(on), 0, "Failed to switch VBUS %s", on ? "on" : "off");
    vbus_on = on;
}

void bus_suspend()
{
    zassert_equal(usb::test::host::bus_suspend(), 0, "Failed to suspend the bus");
}

void bus_resume()
{
    zassert_equal(usb::test::host::bus_resume(), 0, "Failed to resume the bus");
}

/// @brief Resets the bus behind the host stack's back: the host keeps the device's address,
///        so it can't talk to the device afterwards, until it's attached again.
void bus_reset()
{
    zassert_equal(usb::test::host::bus_reset(), 0, "Failed to reset the bus");
    host_device = nullptr;
}

void wait_enumerated()
{
    host_device = usb::test::host::wait_for_device();
    zassert_not_null(host_device, "The host doesn't enumerate the device");
}

void wait_removed()
{
    zassert_true(usb::test::host::wait_for_removal(), "The host still sees the device");
    host_device = nullptr;
}

/// @brief The host doesn't see the device, for a while.
void expect_not_attached()
{
    zassert_is_null(usb::test::host::wait_for_device(300ms), "The host sees the device");
}

/// @brief Processed in order with the transfers, so the ones before it are processed when it
///        returns.
void sync_usb_thread()
{
    zassert_not_null(host_device);
    const usb::control::request req{usb::direction::IN,
                                    usb::control::request::type::VENDOR,
                                    usb::control::request::recipient::INTERFACE,
                                    VENDOR_RUN_OPS,
                                    0,
                                    0,
                                    1};
    zassert_true(host_device->control_in<uint8_t>(req).exact_size(), "Vendor request failed");
}

bool set_remote_wakeup_feature(bool enable)
{
    using namespace usb::standard::device;
    return host_device->control_out(
        {enable ? SET_FEATURE : CLEAR_FEATURE, uint16_t(feature::REMOTE_WAKEUP)});
}

void host_write(std::string_view text)
{
    size_t transferred = 0;
    int err = usb::test::bulk_transfer(
        host_device, uint8_t(BULK_OUT),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()),
        transferred, 1000ms);
    zassert_equal(err, 0, "Bulk OUT transfer failed: %d", err);
}

void host_read(std::string_view text)
{
    std::array<uint8_t, 64> data{};
    size_t transferred = 0;
    int err = usb::test::bulk_transfer(host_device, uint8_t(BULK_IN), std::span<uint8_t>(data),
                                       transferred, 1000ms);
    zassert_equal(err, 0, "Bulk IN transfer failed: %d", err);
    zassert_true(std::string_view(reinterpret_cast<const char*>(data.data()), transferred) == text,
                 "Bulk IN received unexpected data");
}

/// @brief Blocks the c2usb thread in an IN completion, so the bus events that follow queue up.
void block_usb_thread()
{
    test_function().block_next_in_completion();
    zassert_equal(test_function().send("block"), usb::result::ok);
    host_read("block");
    zassert_true(test_function().wait_blocked(), "The c2usb thread didn't block");
}

/// @brief Lets the c2usb thread go on, and checks that it was blocked in the IN completion.
record_log unblock_usb_thread()
{
    // the virtual UDC delivers the bus events from its own thread: let it pass them all to
    // udc_mac, so they all wait for the c2usb thread
    this_thread::sleep_for(20ms);
    test_function().unblock();
    auto l = collect();
    zassert_true(l.size > 0);
    expect_kind(l, 0, kind::EP_IN);
    zassert_equal(l.at(0).result, 0, "The blocking IN transfer failed");
    return l;
}

// --- device state checks -------------------------------------------------------------------

void expect_state(state power, bool configured)
{
    zassert_equal(dev().power_state(), power, "Power state %u, expected %u",
                  unsigned(dev().power_state()), unsigned(power));
    zassert_equal(dev().configured(), configured, "Configured %u, expected %u",
                  dev().configured(), configured);
}

void expect_attached(bool attached)
{
    zassert_equal(udc_is_enabled(udc_dev), attached, "UDC enabled %u, expected %u",
                  udc_is_enabled(udc_dev), attached);
}

/// @brief The steady state of most tests: VBUS on, open, enumerated and configured by the host.
void attach()
{
    if (dev().is_open())
    {
        dev().close();
        wait_removed();
    }
    if (not vbus_on)
    {
        vbus(true);
        // a closed device only reports VBUS
        std::ignore = collect();
        zassert_equal(dev().power_state(), state::L2_SUSPEND);
    }
    k_msgq_purge(&records);
    dev().open();
    wait_enumerated();
    auto l = collect();
    // the reset of the new connection, then the configuration
    expect_size(l, 3);
    expect_event(l, 0, POWER_EV, state::L0_ON, false);
    expect_event(l, 1, CONFIG_EV, state::L0_ON, true);
    expect_kind(l, 2, kind::ENABLE);
    expect_state(state::L0_ON, true);
}

} // namespace

// --- attach and detach -------------------------------------------------------------------------

ZTEST(c2usb_usb_power_virtual, test_close_deconfigures_before_returning)
{
    dev().close();
    // all of it has run by the time close() returns
    auto l = collect_now();
    expect_size(l, 4);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    expect_event(l, 2, CONFIG_EV, state::L0_ON, false);
    expect_event(l, 3, POWER_EV, state::L2_SUSPEND, false);
    expect_state(state::L2_SUSPEND, false);
    expect_attached(false);
    zassert_equal(dev().granted_bus_current_uA(), 2'500);
    // and nothing follows
    expect_size(collect(), 0);
    wait_removed();
    zassert_equal(test_function().send("closed"), usb::result::connection_reset,
                  "Send accepted while closed");
}

ZTEST(c2usb_usb_power_virtual, test_close_and_open_twice)
{
    dev().close();
    std::ignore = collect();
    dev().close();
    expect_size(collect(), 0);
    wait_removed();

    dev().open();
    dev().open();
    wait_enumerated();
    auto l = collect();
    expect_size(l, 3);
    expect_event(l, 0, POWER_EV, state::L0_ON, false);
    expect_event(l, 1, CONFIG_EV, state::L0_ON, true);
    expect_kind(l, 2, kind::ENABLE);
}

ZTEST(c2usb_usb_power_virtual, test_close_and_open_while_suspended)
{
    bus_suspend();
    std::ignore = collect();
    expect_state(state::L2_SUSPEND, true);

    dev().close();
    auto l = collect_now();
    // already suspended, only the configuration changes
    expect_size(l, 3);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    expect_event(l, 2, CONFIG_EV, state::L2_SUSPEND, false);
    wait_removed();

    // the host resets the new connection, which ends the suspend
    attach();
}

// --- suspend and resume ------------------------------------------------------------------------

ZTEST(c2usb_usb_power_virtual, test_suspend_resume_keeps_configuration)
{
    for (int i = 0; i < 3; ++i)
    {
        bus_suspend();
        auto l = collect();
        expect_size(l, 2);
        expect_fn_power(l, 0, state::L2_SUSPEND, false);
        expect_event(l, 1, POWER_EV, state::L2_SUSPEND, true);
        zassert_equal(dev().granted_bus_current_uA(), 2'500);

        bus_resume();
        l = collect();
        expect_size(l, 2);
        expect_fn_power(l, 0, state::L0_ON, false);
        expect_event(l, 1, POWER_EV, state::L0_ON, true);
        zassert_equal(dev().granted_bus_current_uA(), MAX_POWER_MA * 1'000);
    }
    // the pending receive survived
    host_write("kept");
    auto l = collect();
    expect_size(l, 1);
    expect_kind(l, 0, kind::EP_OUT);
    zassert_equal(l.at(0).size, 4);
}

ZTEST(c2usb_usb_power_virtual, test_send_accepted_while_suspended)
{
    bus_suspend();
    std::ignore = collect();
    // sending is not rejected in suspend, the transfer completes once the host reads it
    zassert_equal(test_function().send("asleep"), usb::result::ok,
                  "Send rejected on a suspended bus");

    bus_resume();
    std::ignore = collect();
    host_read("asleep");
    auto l = collect();
    expect_size(l, 1);
    expect_kind(l, 0, kind::EP_IN);
    zassert_equal(l.at(0).result, 0);
}

// --- bus reset ---------------------------------------------------------------------------------

ZTEST(c2usb_usb_power_virtual, test_reset_deconfigures)
{
    bus_reset();
    auto l = collect();
    expect_size(l, 3);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    // already in L0, only the configuration changes
    expect_event(l, 2, CONFIG_EV, state::L0_ON, false);
    expect_state(state::L0_ON, false);
    zassert_equal(dev().granted_bus_current_uA(), 100'000);
}

ZTEST(c2usb_usb_power_virtual, test_reset_from_suspend)
{
    bus_suspend();
    std::ignore = collect();
    bus_reset();
    auto l = collect();
    expect_size(l, 3);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    // one event for both changes
    expect_event(l, 2, POWER_EV | CONFIG_EV, state::L0_ON, false);
    expect_state(state::L0_ON, false);
}

ZTEST(c2usb_usb_power_virtual, test_reset_while_unconfigured)
{
    zassert_true(host_device->set_configuration(0));
    auto l = collect();
    expect_size(l, 3);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    expect_event(l, 2, CONFIG_EV, state::L0_ON, false);

    bus_reset();
    // no change to report
    expect_size(collect(), 0);
    expect_state(state::L0_ON, false);
}

// --- configuration -----------------------------------------------------------------------------

ZTEST(c2usb_usb_power_virtual, test_set_configuration_again_restarts_function)
{
    zassert_true(host_device->set_configuration(1));
    auto l = collect();
    expect_size(l, 4);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    expect_event(l, 2, CONFIG_EV, state::L0_ON, true);
    expect_kind(l, 3, kind::ENABLE);

    host_write("again");
    l = collect();
    expect_size(l, 1);
    expect_kind(l, 0, kind::EP_OUT);
    zassert_equal(l.at(0).result, 0);
}

ZTEST(c2usb_usb_power_virtual, test_granted_current)
{
    zassert_equal(dev().granted_bus_current_uA(), MAX_POWER_MA * 1'000);
    zassert_true(host_device->set_configuration(0));
    std::ignore = collect();
    zassert_equal(dev().granted_bus_current_uA(), 100'000);
    zassert_true(host_device->set_configuration(1));
    std::ignore = collect();
    zassert_equal(dev().granted_bus_current_uA(), MAX_POWER_MA * 1'000);
    bus_suspend();
    std::ignore = collect();
    zassert_equal(dev().granted_bus_current_uA(), 2'500);
    vbus(false);
    std::ignore = collect();
    zassert_equal(dev().granted_bus_current_uA(), 0);
}

// --- VBUS --------------------------------------------------------------------------------------

ZTEST(c2usb_usb_power_virtual, test_power_loss_while_configured)
{
    vbus(false);
    auto l = collect();
    expect_size(l, 3);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    expect_event(l, 2, POWER_EV | CONFIG_EV, state::L3_OFF, false);
    expect_state(state::L3_OFF, false);
    expect_attached(false);
    wait_removed();

    vbus(true);
    wait_enumerated();
    l = collect();
    expect_size(l, 4);
    expect_event(l, 0, POWER_EV, state::L2_SUSPEND, false);
    expect_event(l, 1, POWER_EV, state::L0_ON, false);
    expect_event(l, 2, CONFIG_EV, state::L0_ON, true);
    expect_kind(l, 3, kind::ENABLE);
}

ZTEST(c2usb_usb_power_virtual, test_power_loss_while_suspended)
{
    bus_suspend();
    std::ignore = collect();
    vbus(false);
    auto l = collect();
    expect_size(l, 3);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    expect_event(l, 2, POWER_EV | CONFIG_EV, state::L3_OFF, false);
    expect_attached(false);
    wait_removed();
}

ZTEST(c2usb_usb_power_virtual, test_vbus_cycle_while_closed)
{
    dev().close();
    std::ignore = collect();
    wait_removed();

    vbus(false);
    auto l = collect();
    expect_size(l, 1);
    expect_event(l, 0, POWER_EV, state::L3_OFF, false);

    vbus(true);
    l = collect();
    expect_size(l, 1);
    expect_event(l, 0, POWER_EV, state::L2_SUSPEND, false);
    // VBUS doesn't attach a closed device
    expect_not_attached();
    expect_attached(false);

    dev().open();
    wait_enumerated();
    l = collect();
    expect_size(l, 3);
    expect_event(l, 0, POWER_EV, state::L0_ON, false);
}

ZTEST(c2usb_usb_power_virtual, test_open_without_vbus)
{
    vbus(false);
    std::ignore = collect();
    dev().close();
    expect_size(collect_now(), 0);
    dev().open();
    // stays detached until VBUS is back
    expect_not_attached();
    expect_attached(false);
    expect_state(state::L3_OFF, false);
    expect_size(collect(), 0);

    vbus(true);
    wait_enumerated();
    auto l = collect();
    expect_size(l, 4);
    expect_event(l, 0, POWER_EV, state::L2_SUSPEND, false);
    expect_event(l, 1, POWER_EV, state::L0_ON, false);
}

ZTEST(c2usb_usb_power_virtual, test_close_without_vbus)
{
    vbus(false);
    std::ignore = collect();
    dev().close();
    // already detached and deconfigured
    expect_size(collect(), 0);
    expect_state(state::L3_OFF, false);
}

// --- remote wakeup -----------------------------------------------------------------------------

ZTEST(c2usb_usb_power_virtual, test_remote_wakeup_refused_without_permission)
{
    zassert_false(dev().allows_remote_wakeup());
    zassert_equal(dev().remote_wakeup(), usb::result::operation_not_permitted);
    bus_suspend();
    auto l = collect();
    expect_fn_power(l, 0, state::L2_SUSPEND, false);
    zassert_equal(dev().remote_wakeup(), usb::result::operation_not_permitted);
    expect_state(state::L2_SUSPEND, true);
}

ZTEST(c2usb_usb_power_virtual, test_remote_wakeup_when_suspended)
{
    zassert_true(set_remote_wakeup_feature(true));
    zassert_true(dev().allows_remote_wakeup());
    zassert_equal(dev().remote_wakeup(), usb::result::already_connected);

    bus_suspend();
    auto l = collect();
    expect_size(l, 2);
    // the function learns that it may wake the host
    expect_fn_power(l, 0, state::L2_SUSPEND, true);
    zassert_equal(dev().remote_wakeup(), usb::result::ok);

    // the host answers with a resume, the permission stays
    bus_resume();
    l = collect();
    expect_fn_power(l, 0, state::L0_ON, true);
    zassert_true(dev().allows_remote_wakeup());

    zassert_true(set_remote_wakeup_feature(false));
    zassert_false(dev().allows_remote_wakeup());
}

ZTEST(c2usb_usb_power_virtual, test_remote_wakeup_permission_cleared_by_reset)
{
    zassert_true(set_remote_wakeup_feature(true));
    bus_suspend();
    std::ignore = collect();
    bus_reset();
    std::ignore = collect();
    zassert_false(dev().allows_remote_wakeup());
    zassert_equal(dev().remote_wakeup(), usb::result::operation_not_permitted);
}

ZTEST(c2usb_usb_power_virtual, test_remote_wakeup_permission_cleared_by_close)
{
    zassert_true(set_remote_wakeup_feature(true));
    dev().close();
    zassert_false(dev().allows_remote_wakeup());
    zassert_equal(dev().remote_wakeup(), usb::result::operation_not_permitted);
    std::ignore = collect();
    wait_removed();

    // a new connection starts without it
    attach();
    zassert_false(dev().allows_remote_wakeup());
}

ZTEST(c2usb_usb_power_virtual, test_remote_wakeup_permission_cleared_by_power_loss)
{
    zassert_true(set_remote_wakeup_feature(true));
    vbus(false);
    std::ignore = collect();
    zassert_false(dev().allows_remote_wakeup());
    zassert_equal(dev().remote_wakeup(), usb::result::operation_not_permitted);
}

// --- bus events while the c2usb thread is busy -------------------------------------------------

ZTEST(c2usb_usb_power_virtual, test_completion_before_reset_is_delivered)
{
    // the receive completes before the reset, so it's delivered, and not cancelled by the reset
    block_usb_thread();
    host_write("before");
    bus_reset();
    auto l = unblock_usb_thread();
    expect_size(l, 4);
    expect_kind(l, 1, kind::EP_OUT);
    zassert_equal(l.at(1).result, 0, "The receive before the reset failed: %d", l.at(1).result);
    zassert_equal(l.at(1).size, 6);
    zassert_mem_equal(l.at(1).data.data(), "before", 6);
    expect_kind(l, 2, kind::DISABLE);
    expect_event(l, 3, CONFIG_EV, state::L0_ON, false);
}

ZTEST(c2usb_usb_power_virtual, test_resets_coalesce)
{
    block_usb_thread();
    bus_reset();
    bus_reset();
    bus_reset();
    auto l = unblock_usb_thread();
    expect_size(l, 4);
    expect_kind(l, 1, kind::DISABLE);
    expect_cancelled(l, 2, kind::EP_OUT);
    expect_event(l, 3, CONFIG_EV, state::L0_ON, false);
}

ZTEST(c2usb_usb_power_virtual, test_suspend_and_resume_while_busy)
{
    // the levels are applied, a suspend that ended meanwhile is no change
    block_usb_thread();
    bus_suspend();
    bus_resume();
    auto l = unblock_usb_thread();
    expect_size(l, 1);
    expect_state(state::L0_ON, true);

    // the last one counts
    block_usb_thread();
    bus_suspend();
    bus_resume();
    bus_suspend();
    l = unblock_usb_thread();
    expect_size(l, 3);
    expect_fn_power(l, 1, state::L2_SUSPEND, false);
    expect_event(l, 2, POWER_EV, state::L2_SUSPEND, true);
}

ZTEST(c2usb_usb_power_virtual, test_suspend_then_reset_while_busy)
{
    block_usb_thread();
    bus_suspend();
    bus_reset();
    auto l = unblock_usb_thread();
    // the reset ended the suspend
    expect_size(l, 4);
    expect_kind(l, 1, kind::DISABLE);
    expect_cancelled(l, 2, kind::EP_OUT);
    expect_event(l, 3, CONFIG_EV, state::L0_ON, false);
    expect_state(state::L0_ON, false);
}

ZTEST(c2usb_usb_power_virtual, test_reset_then_suspend_while_busy)
{
    block_usb_thread();
    bus_reset();
    bus_suspend();
    auto l = unblock_usb_thread();
    // ends suspended and deconfigured, deconfigured once, and every transition valid
    zassert_equal(l.count(kind::DISABLE), 1);
    expect_state(state::L2_SUSPEND, false);
    state last = state::L0_ON;
    for (size_t i = 0; i < l.size; ++i)
    {
        const auto& r = l.at(i);
        if ((r.k == kind::EVENT) and ((r.flags & POWER_EV) != 0))
        {
            zassert_not_equal(r.power, last, "#%u: power state reported again", unsigned(i));
            last = r.power;
        }
    }
    zassert_equal(last, state::L2_SUSPEND);
}

ZTEST(c2usb_usb_power_virtual, test_power_loss_and_return_while_busy)
{
    block_usb_thread();
    vbus(false);
    vbus(true);
    auto l = unblock_usb_thread();
    // the power loss is processed, then it attaches again
    zassert_equal(l.count(kind::DISABLE), 1);
    bool off = false;
    for (size_t i = 0; i < l.size; ++i)
    {
        off = off or ((l.at(i).k == kind::EVENT) and (l.at(i).power == state::L3_OFF));
    }
    zassert_true(off, "The power loss wasn't reported");
    wait_enumerated();
    std::ignore = collect();
    expect_state(state::L0_ON, true);
}

ZTEST(c2usb_usb_power_virtual, test_close_while_busy)
{
    // close() waits for the c2usb thread, the completion in progress included
    block_usb_thread();
    host_write("queued");
    struct closer_thread
    {
        static void run(void*, void*, void*) { dev().close(); }
    };
    static K_THREAD_STACK_DEFINE(stack, 4096);
    static k_thread thread;
    k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), &closer_thread::run, nullptr,
                    nullptr, nullptr, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
    zassert_equal(k_thread_join(&thread, K_MSEC(100)), -EAGAIN, "close() didn't wait");
    test_function().unblock();
    zassert_equal(k_thread_join(&thread, K_SECONDS(2)), 0, "close() didn't return");
    auto l = collect_now();
    // the completions queued before the detach are delivered first
    expect_size(l, 5);
    expect_kind(l, 0, kind::EP_IN);
    expect_kind(l, 1, kind::EP_OUT);
    zassert_equal(l.at(1).result, 0);
    expect_kind(l, 2, kind::DISABLE);
    expect_event(l, 3, CONFIG_EV, state::L0_ON, false);
    expect_event(l, 4, POWER_EV, state::L2_SUSPEND, false);
    wait_removed();
}

// --- device life cycle -------------------------------------------------------------------------

ZTEST(c2usb_usb_power_virtual, test_destroy_while_configured)
{
    test_device().reset();
    // the destructor closes first
    auto l = collect_now();
    expect_size(l, 4);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    wait_removed();
    expect_attached(false);

    create_device();
    attach();
    host_write("recreated");
    l = collect();
    expect_size(l, 1);
    expect_kind(l, 0, kind::EP_OUT);
    zassert_equal(l.at(0).result, 0);
}

ZTEST(c2usb_usb_power_virtual, test_destroy_while_suspended)
{
    bus_suspend();
    std::ignore = collect();
    test_device().reset();
    wait_removed();
    create_device();
    attach();
}

// --- chapter 9 requests that change or report the device state ---------------------------------

ZTEST(c2usb_usb_power_virtual, test_device_status_follows_remote_wakeup)
{
    auto status = [] {
        auto reply = host_device->control_in<uint16_t>({usb::standard::device::GET_STATUS, 0, 0, 2});
        zassert_true(reply.exact_size(), "GET_STATUS failed");
        return uint16_t(**reply);
    };
    // bus powered, remote wakeup disabled
    zassert_equal(status(), 0);
    zassert_true(set_remote_wakeup_feature(true));
    zassert_equal(status(), 2);
    zassert_true(set_remote_wakeup_feature(false));
    zassert_equal(status(), 0);
    expect_size(collect(), 0);
}

ZTEST(c2usb_usb_power_virtual, test_set_configuration_invalid_index)
{
    zassert_false(host_device->set_configuration(2), "Invalid configuration accepted");
    // nothing changes
    expect_size(collect(), 0);
    expect_state(state::L0_ON, true);
    sync_usb_thread();
}

ZTEST(c2usb_usb_power_virtual, test_set_interface_restarts_function)
{
    using namespace usb::standard::interface;
    zassert_true(host_device->control_out({SET_INTERFACE, 0, 0}), "SET_INTERFACE failed");
    auto l = collect();
    // the same configuration stays, the function restarts its alternate setting
    expect_size(l, 3);
    expect_kind(l, 0, kind::DISABLE);
    expect_cancelled(l, 1, kind::EP_OUT);
    expect_kind(l, 2, kind::ENABLE);

    zassert_false(host_device->control_out({SET_INTERFACE, 1, 0}),
                  "Missing alternate setting accepted");
    expect_size(collect(), 0);
    auto alt = host_device->control_in<uint8_t>({GET_INTERFACE, 0, 0, 1});
    zassert_true(alt.exact_size(), "GET_INTERFACE failed");
    zassert_equal(**alt, 0);
}

ZTEST(c2usb_usb_power_virtual, test_requests_to_missing_interface)
{
    using namespace usb::standard::interface;
    zassert_false(host_device->control_out({SET_INTERFACE, 0, 1}), "Missing interface accepted");
    zassert_false(host_device->control_in<uint8_t>({GET_INTERFACE, 0, 1, 1}).has_data(),
                  "Missing interface answered");
    expect_size(collect(), 0);
    sync_usb_thread();
}

ZTEST(c2usb_usb_power_virtual, test_set_address_while_configured)
{
    // USB 2.0 9.4.6: the behavior is unspecified while configured, c2usb refuses it
    zassert_false(host_device->control_out({usb::standard::device::SET_ADDRESS, 9}),
                  "SET_ADDRESS accepted while configured");
    // the device still answers at its address
    expect_size(collect(), 0);
    sync_usb_thread();
}

ZTEST(c2usb_usb_power_virtual, test_unsupported_test_mode)
{
    // the virtual controller has no test modes
    zassert_false(host_device->control_out({usb::standard::device::SET_FEATURE,
                                            uint16_t(usb::standard::device::feature::TEST_MODE),
                                            0x0100}),
                  "Unsupported test mode accepted");
    expect_size(collect(), 0);
    sync_usb_thread();
}

static void* test_setup()
{
    zassert_equal(usb::test::host::start(), 0, "Failed to start USB host");
    create_device();
    return nullptr;
}

static void test_before(void*)
{
    if (not test_device().has_value())
    {
        create_device();
    }
    attach();
}

static void test_teardown(void*)
{
    test_device().reset();
    zassert_equal(usb::test::host::stop(), 0, "Failed to stop USB host");
}

ZTEST_SUITE(c2usb_usb_power_virtual, nullptr, test_setup, test_before, nullptr, test_teardown);
