// Tests the isochronous streams with the loopback function, over Zephyr's virtual controllers.
// These treat isochronous endpoints as bulk ones: the device NAKs when nothing is queued, and the
// host retries. So the order of the packets and the cancellations are tested, but not the timing,
// nor the loss of packets.
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/irq_offload.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/ztest.h>

#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include <span>

#include <usb/df/config_factory.hpp>
#include <usb/df/device.hpp>
#include <usb/df/vendor/iso_loopback.hpp>
#include <usb/df/vendor/zephyr/udc_mac.hpp>
#include <usb/product_info.hpp>
#include <usb/standard/requests.hpp>
#include <usb_host.hpp>
#include <zephyr/thread.hpp>

LOG_MODULE_REGISTER(c2usb_usb_iso_virtual, LOG_LEVEL_INF);

using namespace zephyr;
using namespace std::chrono_literals;

namespace
{
constexpr usb::product_info PRODUCT_INFO{0x2fe3, "C2USB", 0x1204, "C2USB Isochronous Test",
                                         usb::version("1.0")};
constexpr usb::endpoint::address ISO_OUT{0x01};
constexpr usb::endpoint::address ISO_IN{0x81};
// the virtual device controller has no high bandwidth endpoints
constexpr size_t MAX_PAYLOAD = 1024;
constexpr uint8_t SETTINGS = 1 + usb::df::loopback::iso_function_base::ALT_SETTINGS;

using loopback_function = usb::df::loopback::iso_function<MAX_PAYLOAD>;

loopback_function& function()
{
    static loopback_function fn{"iso-loopback"};
    return fn;
}

/// @brief Records the SOFs it gets.
class sof_function final : public usb::df::function
{
  public:
    sof_function()
        : usb::df::function(0)
    {}
    auto config_entry()
    {
        return usb::df::config::to_elements(
            {usb::df::config::interface(*this, 0, 0, true)});
    }
    [[nodiscard]] uint32_t ticks() const { return ticks_; }
    [[nodiscard]] unsigned calls() const { return calls_; }

  private:
    void describe_config(const usb::df::config::interface&, uint8_t if_index,
                         usb::df::buffer& buffer) const override
    {
        auto* desc = buffer.allocate<usb::standard::descriptor::interface>();
        desc->bInterfaceNumber = if_index;
        desc->bInterfaceClass = 0xff;
    }
    void sof_callback(const usb::df::config::interface&, uint32_t ticks) override
    {
        ticks_ = ticks;
        calls_ = calls_ + 1;
    }

    std::atomic<uint32_t> ticks_{};
    std::atomic<unsigned> calls_{};
};

sof_function& sof_probe()
{
    static sof_function fn;
    return fn;
}

template <usb::speed SPEED>
const auto& test_config()
{
    static const auto config = usb::df::config::make_config(
        usb::df::config::header(usb::df::config::power::bus(100)),
        function().config_entry(
            ISO_OUT, ISO_IN,
            usb::endpoint::packet_size_limit(usb::endpoint::type::ISOCHRONOUS, SPEED))
,
        sof_probe().config_entry()
    );
    return config;
}

usb::df::zephyr::udc_mac& usb_mac()
{
    static usb::df::zephyr::udc_mac mac{DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), 512};
    return mac;
}

std::optional<usb::df::device_instance<usb::speeds(usb::speed::FULL, usb::speed::HIGH)>>&
test_device()
{
    static std::optional<usb::df::device_instance<usb::speeds(usb::speed::FULL, usb::speed::HIGH)>>
        dev;
    return dev;
}

usb::test::device* host_device{};

int host_interface()
{
    auto value = host_device->control_in<uint8_t>(
        {usb::standard::interface::GET_INTERFACE, 0, uint8_t(0), 1});
    return value.exact_size() ? **value : -1;
}

/// @brief SET_INTERFACE, and the same change in the host's endpoints.
void select(uint8_t alt)
{
    zassert_equal(usbh_device_interface_set(host_device, 0, alt, false), 0);
    zassert_equal(host_interface(), alt, "SET_INTERFACE %u failed", alt);
}

/// @return the packet size of the setting, as the host knows it from the descriptors
size_t packet_size(uint8_t alt)
{
    const auto* desc = host_device->ep_out[ISO_OUT.number()].desc;
    zassert_not_null(desc, "No OUT endpoint in setting %u", alt);
    zassert_equal(desc->bmAttributes, 1);
    zassert_equal(desc->wMaxPacketSize, MAX_PAYLOAD >> (3 - alt), "Packet size %u in setting %u",
                  desc->wMaxPacketSize, alt);
    return desc->wMaxPacketSize;
}

/// @brief Reports a SOF as a UDC driver's ISR does (udc_virtual reports none).
void send_sof()
{
    irq_offload(
        [](const void* arg)
        {
            const auto* dev = static_cast<const device*>(arg);
            const udc_event event{.type = UDC_EVT_SOF, .dev = dev};
            static_cast<udc_data*>(dev->data)->event_cb(dev, &event);
        },
        usb_mac().driver_device());
}

std::array<uint8_t, MAX_PAYLOAD> tx;
std::array<uint8_t, MAX_PAYLOAD> rx;

size_t numbered_size(uint32_t number, size_t limit)
{
    // the largest packets too
    return sizeof(number) + ((number * 37) % (limit - sizeof(number) + 1));
}

void host_write(uint32_t number, size_t limit)
{
    const size_t size = numbered_size(number, limit);
    std::memset(tx.data(), static_cast<int>(number), size);
    std::memcpy(tx.data(), &number, sizeof(number));
    size_t transferred = 0;
    const int err = usb::test::bulk_transfer(
        host_device, ISO_OUT, std::span<const uint8_t>(tx.data(), size), transferred, 1000ms);
    zassert_equal(err, 0, "OUT packet %u failed: %d", number, err);
}

/// @brief Reads a packet, after any ZLPs.
void host_expect(uint32_t number, size_t limit)
{
    for (unsigned zlps = 0; zlps < 8; ++zlps)
    {
        size_t transferred = 0;
        const int err = usb::test::bulk_transfer(
            host_device, ISO_IN, std::span<uint8_t>(rx.data(), limit), transferred, 1000ms);
        zassert_equal(err, 0, "IN packet %u failed: %d", number, err);
        if (transferred == 0)
        {
            continue;
        }
        uint32_t received = 0;
        std::memcpy(&received, rx.data(), sizeof(received));
        zassert_equal(received, number, "Packet %u received instead of %u", received, number);
        zassert_equal(transferred, numbered_size(number, limit), "Packet %u has %zu bytes", number,
                      transferred);
        zassert_true(std::ranges::all_of(
                         std::span<const uint8_t>(rx.data(), transferred).subspan(sizeof(number)),
                         [number](uint8_t b) { return b == uint8_t(number); }),
                     "Packet %u is corrupted", number);
        return;
    }
    zassert_true(false, "Packet %u isn't sent back", number);
}

void loop_back(uint8_t alt, unsigned count)
{
    const size_t limit = packet_size(alt);
    static uint32_t number;
    for (unsigned i = 0; i < count; ++i)
    {
        // several are queued in the function
        constexpr unsigned BURST = 3;
        for (unsigned j = 0; j < BURST; ++j)
        {
            host_write(number + j, limit);
        }
        send_sof();
        for (unsigned j = 0; j < BURST; ++j)
        {
            host_expect(number + j, limit);
        }
        number += BURST;
    }
}

void expect_no_failure()
{
    for (const auto* stream : {&function().out(), &function().in()})
    {
        zassert_equal(stream->underruns(), 0, "%u underruns", stream->underruns());
    }
    zassert_equal(function().dropped(), 0);
}

} // namespace

ZTEST(c2usb_usb_iso_virtual, test_no_endpoint_in_setting_0)
{
    select(0);
    zassert_is_null(host_device->ep_out[ISO_OUT.number()].desc);
    zassert_is_null(host_device->ep_in[ISO_IN.number()].desc);
    zassert_false(function().out().in_flight());
    zassert_false(function().in().in_flight());
}

ZTEST(c2usb_usb_iso_virtual, test_loopback_in_order)
{
    for (uint8_t alt = 1; alt < SETTINGS; ++alt)
    {
        select(alt);
        loop_back(alt, 200);
    }
    expect_no_failure();
}

ZTEST(c2usb_usb_iso_virtual, test_set_interface_repeated)
{
    constexpr unsigned REPETITIONS = 1000;
    std::array<std::array<unsigned, SETTINGS>, SETTINGS> changes{};
    uint8_t from = 0;
    uint32_t random = 1;
    for (unsigned i = 0; i < REPETITIONS; ++i)
    {
        random = (random * 1103515245U) + 12345U;
        const auto alt = uint8_t((random >> 16) % SETTINGS);
        select(alt);
        changes[from][alt]++;
        from = alt;
        zassert_equal(function().out().in_flight(), alt != 0, "OUT in setting %u", alt);
        zassert_equal(function().in().in_flight(), alt != 0, "IN in setting %u", alt);
        if ((alt != 0) and ((i % 10) == 0))
        {
            loop_back(alt, 1);
        }
    }
    for (const auto& row : changes)
    {
        for (const auto count : row)
        {
            zassert_true(count > 0, "A change of settings isn't tested");
        }
    }
    expect_no_failure();
}

ZTEST(c2usb_usb_iso_virtual, test_reconfigure)
{
    for (unsigned i = 0; i < 20; ++i)
    {
        select(uint8_t(1 + (i % 3)));
        zassert_true(host_device->set_configuration(1));
        zassert_equal(host_interface(), 0);
        zassert_false(function().out().in_flight());
        select(0);
        select(uint8_t(1 + (i % 3)));
        loop_back(uint8_t(1 + (i % 3)), 2);
    }
    expect_no_failure();
}

ZTEST(c2usb_usb_iso_virtual, test_sofs_are_counted_in_the_isr)
{
    const auto& probe = sof_probe();
    send_sof();
    this_thread::sleep_for(10ms);
    const auto ticks = probe.ticks();
    const auto calls = probe.calls();
    // the c2usb thread can't run, and gets the SOFs merged
    k_sched_lock();
    for (unsigned i = 0; i < 100; ++i)
    {
        send_sof();
    }
    k_sched_unlock();
    this_thread::sleep_for(10ms);
    zassert_equal(probe.ticks() - ticks, 100);
    // the first one wakes the thread, the others may be left for another pass
    const auto merged_calls = probe.calls() - calls;
    zassert_true((merged_calls == 1) or (merged_calls == 2), "%u calls", merged_calls);
}

static void* test_setup()
{
    zassert_equal(usb::test::host::start(), 0, "Failed to start USB host");

    auto& dev = test_device().emplace(usb_mac(), PRODUCT_INFO);
    dev.set_config_for_speed(test_config<usb::speed::FULL>(), usb::speed::FULL);
    if constexpr (usb::df::zephyr::udc_mac::supported_speeds().includes(usb::speed::HIGH))
    {
        dev.set_config_for_speed(test_config<usb::speed::HIGH>(), usb::speed::HIGH);
    }
    dev.open();

    zassert_equal(usb::test::host::bus_resume(), 0, "Failed to issue bus resume");
    zassert_equal(usb::test::host::bus_reset(), 0, "Failed to issue bus reset");
    zassert_equal(usb::test::host::sof_enable(), 0, "Failed to enable SOF generation");
    this_thread::sleep_for(10ms);

    host_device = usb::test::host::wait_for_device();
    zassert_not_null(host_device, "No USB device enumerated on virtual host");
    return nullptr;
}

static void test_teardown(void*)
{
    test_device()->close();
    test_device().reset();
    zassert_equal(usb::test::host::stop(), 0, "Failed to stop USB host");
}

ZTEST_SUITE(c2usb_usb_iso_virtual, nullptr, test_setup, nullptr, nullptr, test_teardown);
