// SPDX-License-Identifier: MPL-2.0
#include "usb/df/config.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ios>
#include <iterator>
#include <ostream>
#include "acm_fixture.hpp"
#include "death_test.hpp"
#include "hid/example/high_resolution_mouse.hpp"
#include "hid/example/simple_keyboard.hpp"
#include "test_framework.hpp"
#include "usb/base.hpp"
#include "usb/class/cdc.hpp"
#include "usb/class/hid.hpp"
#include "usb/df/class/dfu.hpp"
#include "usb/df/class/hid.hpp"
#include "usb/df/config_factory.hpp"
#include "usb/df/message.hpp"
#include "usb/df/stream/base.hpp"
#include "usb/df/vendor/microsoft/xinput.hpp"
#include "usb/endpoint.hpp"
#include "usb/standard/descriptors.hpp"

namespace usb::df::config
{
static_assert(std::input_iterator<interface_view::iterator>);
static_assert(std::default_initializable<interface_view::iterator>);
static_assert(std::sentinel_for<interface_view::sentinel, interface_view::iterator>);
static_assert(std::input_iterator<interface_view::reverse_view::iterator>);
static_assert(std::input_iterator<endpoint_view::iterator>);
static_assert(std::input_iterator<active_endpoint_view::iterator>);

std::ostream& operator<<(std::ostream& os, const interface& iface)
{
    os << std::hex << std::bit_cast<std::uintptr_t>(&iface) << std::dec << "\n";
    return os;
}
std::ostream& operator<<(std::ostream& os, const view& cfg)
{
    os << std::hex << std::bit_cast<std::uintptr_t>(cfg) << std::dec << "\n";
    return os;
}
} // namespace usb::df::config

namespace
{
class dummy_function : public usb::df::function
{
  public:
    constexpr explicit dummy_function(usb::istring owned_strings = 1)
        : usb::df::function(owned_strings)
    {}

    void describe_config(const usb::df::config::interface&, uint8_t,
                         usb::df::buffer&) const override
    {}
};

constexpr auto bulk_ep(uint8_t addr, uint16_t mps = 64)
{
    return usb::standard::descriptor::endpoint::bulk(usb::endpoint::address(addr), mps);
}

using ep_desc = usb::standard::descriptor::endpoint;

constexpr ep_desc iso_ep(uint8_t addr, uint16_t mps, uint8_t interval)
{
    auto desc = ep_desc::isochronous(usb::endpoint::address(addr), mps,
                                     usb::endpoint::isochronous::sync::NONE,
                                     usb::endpoint::isochronous::usage::DATA);
    desc.bInterval = interval;
    return desc;
}

std::array<uint8_t, sizeof(ep_desc)> desc_bytes(const ep_desc& desc)
{
    std::array<uint8_t, sizeof(ep_desc)> bytes{};
    std::memcpy(bytes.data(), &desc, sizeof(desc));
    return bytes;
}

/// @brief  Checks that the descriptor survives the trip into a config element and back.
bool round_trips(const ep_desc& desc, bool unused = false)
{
    const usb::df::config::endpoint ep{desc, unused};
    const auto out = ep.descriptor();
    return (desc_bytes(out) == desc_bytes(desc)) and ep.valid() and (ep.unused() == unused) and
           (ep.address() == desc.address()) and (ep.type() == desc.bmAttributes.type) and
           (ep.max_packet_size() == desc.wMaxPacketSize) and (ep.interval() == desc.bInterval);
}

/// @brief  A stream that only records its packet sizes per alternate setting, for describing.
class dummy_stream : public usb::df::stream::base
{
  public:
    constexpr dummy_stream() = default;

    void attach(usb::df::mac&, usb::df::ep_handle, const usb::df::config::endpoint&,
                uint8_t) override
    {}
    void detach() override {}
    void complete(const usb::df::transfer&) override {}
    [[nodiscard]] bool in_flight() const override { return false; }
    // setting 0: zero bandwidth, setting n: n / 4 of the largest packet size, at most mult 1
    [[nodiscard]] uint16_t max_packet_size(const usb::df::config::endpoint& ep,
                                           uint8_t alt_setting) const override
    {
        const auto size = static_cast<unsigned>(ep.packet_size()) * alt_setting / 4U;
        const auto mult = std::min<unsigned>(ep.additional_transactions(), alt_setting / 4U);
        return static_cast<uint16_t>(size | (mult << 11U));
    }
    [[nodiscard]] iso_attributes iso_attributes_of(uint8_t alt_setting) const override
    {
        if (alt_setting == 0)
        {
            return {};
        }
        return {.sync = usb::endpoint::isochronous::sync::ASYNCHRONOUS,
                .usage = usb::endpoint::isochronous::usage::DATA};
    }
};

/// @brief  A stream with the default per-setting values.
class plain_values_stream : public usb::df::stream::base
{
  public:
    constexpr plain_values_stream() = default;

    void attach(usb::df::mac&, usb::df::ep_handle, const usb::df::config::endpoint&,
                uint8_t) override
    {}
    void detach() override {}
    void complete(const usb::df::transfer&) override {}
    [[nodiscard]] bool in_flight() const override { return false; }
};

/// @brief  Like @ref round_trips, for an isochronous endpoint, which is always streamed.
bool iso_round_trips(const ep_desc& desc)
{
    static plain_values_stream stream{};
    const usb::df::config::endpoint ep{desc, stream};
    const auto out = ep.descriptor();
    return (desc_bytes(out) == desc_bytes(desc)) and ep.valid() and ep.is_stream() and
           (ep.address() == desc.address()) and (ep.type() == desc.bmAttributes.type) and
           (ep.max_packet_size() == desc.wMaxPacketSize) and (ep.interval() == desc.bInterval);
}

} // namespace

SUITE(usb_df_config)
{
    using namespace usb::df;
    using namespace usb::df::config;

    TEST_CASE("stl range contract")
    {
        static dummy_function f0{};
        static dummy_function f1{};

        const auto if0 = interface(f0, 0, 0, true);
        const auto if1 = interface(f1, 1, 0, false);
        const auto cfg =
            make_config(header(power::bus(100)), to_elements({element(if0), element(if1)}));
        const auto cfg_view = view(cfg);

        interface_view::iterator default_it{};
        const bool default_is_end = (default_it == interface_view::iterator{});
        const bool default_matches_end = (default_it == cfg_view.interfaces().end());
        CHECK(default_is_end);
        CHECK(default_matches_end);

        const auto begin = cfg_view.interfaces().begin();
        const auto end = cfg_view.interfaces().end();
        const bool begin_is_valid = (begin != end);
        const bool begin_copy_ok = (begin == begin);
        const bool deref_ok = (&*begin == &cfg_view.interfaces()[0]);
        CHECK(begin_is_valid);
        CHECK(begin_copy_ok);
        CHECK(deref_ok);

        auto copy = begin;
        const bool copy_eq = (copy == begin);
        ++copy;
        const bool copy_advanced = (copy != begin) && (copy != end);
        CHECK(copy_eq);
        CHECK(copy_advanced);

        const auto rev_begin = cfg_view.interfaces().reverse().begin();
        const auto rev_end = cfg_view.interfaces().reverse().end();
        const bool reverse_is_valid = (rev_begin != rev_end);
        const bool reverse_self_equal = (rev_begin == rev_begin);
        const bool reverse_distance_ok = (std::distance(rev_begin, rev_end) == 2);
        const bool reverse_find_ok =
            (std::find_if(rev_begin, rev_end, [](const interface& iface)
                          { return iface.function_index() == 1; }) != rev_end);
        CHECK(reverse_is_valid);
        CHECK(reverse_self_equal);
        CHECK(reverse_distance_ok);
        CHECK(reverse_find_ok);

        auto rev_copy = rev_begin;
        const bool rev_copy_eq = (rev_copy == rev_begin);
        ++rev_copy;
        const bool rev_copy_advanced = (rev_copy != rev_begin) && (rev_copy != rev_end);
        CHECK(rev_copy_eq);
        CHECK(rev_copy_advanced);

        const bool find_sof_ok =
            (std::ranges::find_if(cfg_view.interfaces(), [](const interface& iface)
                                  { return iface.sof_notify(); }) != cfg_view.interfaces().end());
        CHECK(find_sof_ok);
    };

    TEST_CASE("empty config view")
    {
        const auto empty = view();

        CHECK(!empty.valid());
        CHECK(empty.info().config_size() == 0);

        CHECK(empty.interfaces().count() == 0);
        CHECK(empty.endpoints().count() == 0);
        CHECK(empty.active_endpoints().count() == 0);

        auto rev_if = empty.interfaces().reverse();
        CHECK(rev_if.size() == 0);
        {
            const bool rev_if_empty = (rev_if.begin() == rev_if.end());
            CHECK(rev_if_empty);
        }

        auto rev_ep = empty.endpoints().reverse();
        CHECK(rev_ep.size() == 0);
        {
            const bool rev_ep_empty = (rev_ep.begin() == rev_ep.end());
            CHECK(rev_ep_empty);
        }

        CHECK(!empty.interfaces()[0].valid());
        CHECK(!empty.endpoints().at(usb::endpoint::address(0x81)).valid());
    };

    TEST_CASE("empty config list")
    {
        const auto list = view_list();
        CHECK(list.size() == 0);
        CHECK(list.empty());
        CHECK(list[0] == view());
    };

    TEST_CASE("full config")
    {
        static constexpr auto speed = usb::speed::FULL;
        static test::acm_serial serial{};
        static usb::df::hid::function hid_kb{simple_keyboard::instance(),
                                             usb::hid::boot_protocol_mode::KEYBOARD};
        static microsoft::xfunction xpad_kb{high_resolution_mouse::instance()};
        static dfu::runtime_function dfu_runtime{"dfu", [] {}};

        constexpr auto config_header = header(power::bus(500, remote_wakeup));
        const auto shared_config_elems = join_elements(serial.config_entry(
            config::endpoint::bulk(
                usb::endpoint::address(0x01),
                usb::endpoint::packet_size_limit(usb::endpoint::type::BULK, speed)),
            config::endpoint::bulk(
                usb::endpoint::address(0x81),
                usb::endpoint::packet_size_limit(usb::endpoint::type::BULK, speed)),
            config::endpoint(
                config::endpoint::interrupt(
                    usb::endpoint::address(0x8f), sizeof(usb::cdc::notification::header),
                    usb::endpoint::interval::from_rate(speed, std::chrono::milliseconds(128))),
                true)));

        static const auto hid_config =
            make_config(config_header, shared_config_elems,
                        hid_kb.config_entry(speed, usb::endpoint::address(0x82), 1));

        static const auto xpad_config = make_config(
            config_header, shared_config_elems,
            xpad_kb.config_entry(usb::endpoint::address(0x83), 1, usb::endpoint::address(0x03), 1));

        static const auto dfu_config =
            make_config(config_header, shared_config_elems, dfu_runtime.config_entry());

        static const auto configs = make_config_list(hid_config, xpad_config, dfu_config);
        const auto list = view_list(configs);
        CHECK(list.size() == 3);
        CHECK(!list.empty());

        auto view = list[0];
        CHECK(view.valid());
        CHECK(view.info().config_size() == hid_config.size() - 1);
        CHECK(view.interfaces().reverse().size() == hid_config.size() - 1);
        CHECK(view.info().max_power_mA() == config_header.max_power_mA());
        CHECK(view.info().self_powered() == config_header.self_powered());
        CHECK(view.info().remote_wakeup() == config_header.remote_wakeup());

        CHECK(view.interfaces().count() == 3);
        CHECK(view.endpoints().count() == 4);
        CHECK(view.active_endpoints().count() == 3);

        CHECK(&view.interfaces()[0].function() == &serial);
        CHECK(view.interfaces()[0].endpoints().count() == 1);
        CHECK(view.interfaces()[0].endpoints()[0].address() == 0x8f);
        // CHECK(!view.interfaces()[0].endpoints()[1].valid());

        CHECK(&view.interfaces()[1].function() == &serial);
        CHECK(view.interfaces()[1].endpoints().count() == 2);
        CHECK(view.interfaces()[1].endpoints()[0].address() == 0x01);
        CHECK(view.interfaces()[1].endpoints()[1].address() == 0x81);
        // CHECK(!view.interfaces()[1].endpoints()[2].valid());

        CHECK(&view.interfaces()[2].function() == &hid_kb);
        CHECK(view.interfaces()[2].endpoints().count() == 1);
        CHECK(view.interfaces()[2].endpoints()[0].address() == 0x82);
        // CHECK(!view.interfaces()[2].endpoints()[1].valid());

        CHECK(!view.interfaces()[3].valid());

        view = list[1];
        CHECK(view.valid());
        CHECK(view.info().config_size() == xpad_config.size() - 1);
        CHECK(view.interfaces().reverse().size() == xpad_config.size() - 1);

        CHECK(view.interfaces().count() == 3);
        CHECK(view.endpoints().count() == 5);
        CHECK(view.active_endpoints().count() == 4);

        CHECK(&view.interfaces()[0].function() == &serial);
        CHECK(view.interfaces()[0].endpoints().count() == 1);
        CHECK(view.interfaces()[0].endpoints()[0].address() == 0x8f);
        // CHECK(!view.interfaces()[0].endpoints()[1].valid());

        CHECK(&view.interfaces()[1].function() == &serial);
        CHECK(view.interfaces()[1].endpoints().count() == 2);
        CHECK(view.interfaces()[1].endpoints()[0].address() == 0x01);
        CHECK(view.interfaces()[1].endpoints()[1].address() == 0x81);
        // CHECK(!view.interfaces()[1].endpoints()[2].valid());

        CHECK(&view.interfaces()[2].function() == &xpad_kb);
        CHECK(view.interfaces()[2].endpoints().count() == 2);
        CHECK(view.interfaces()[2].endpoints()[0].address() == 0x83);
        CHECK(view.interfaces()[2].endpoints()[1].address() == 0x03);
        // CHECK(!view.interfaces()[2].endpoints()[2].valid());

        CHECK(!view.interfaces()[3].valid());

        view = list[2];
        CHECK(view.valid());
        CHECK(view.info().config_size() == dfu_config.size() - 1);
        CHECK(view.interfaces().reverse().size() == dfu_config.size() - 1);

        CHECK(view.interfaces().count() == 3);
        CHECK(view.endpoints().count() == 3);
        CHECK(view.active_endpoints().count() == 2);

        CHECK(&view.interfaces()[0].function() == &serial);
        CHECK(view.interfaces()[0].endpoints().count() == 1);
        CHECK(view.interfaces()[0].endpoints()[0].address() == 0x8f);
        // CHECK(!view.interfaces()[0].endpoints()[1].valid());

        CHECK(&view.interfaces()[1].function() == &serial);
        CHECK(view.interfaces()[1].endpoints().count() == 2);
        CHECK(view.interfaces()[1].endpoints()[0].address() == 0x01);
        CHECK(view.interfaces()[1].endpoints()[1].address() == 0x81);
        // CHECK(!view.interfaces()[1].endpoints()[2].valid());

        CHECK(&view.interfaces()[2].function() == &dfu_runtime);
        CHECK(view.interfaces()[2].endpoints().count() == 0);

        view = list[3];
        CHECK(!view.valid());
        CHECK(!view.info().config_size());
    };

    TEST_CASE("mutating configuration")
    {
        constexpr auto config_header = header(power::bus(500, remote_wakeup));
        static test::acm_serial serial{};
        static usb::df::hid::function hid_kb{simple_keyboard::instance(),
                                             usb::hid::boot_protocol_mode::KEYBOARD};
        static microsoft::xfunction xpad_kb{high_resolution_mouse::instance()};
        static dfu::runtime_function dfu_runtime{"dfu", [] {}};

        builder<> cfg{config_header, usb::speed::HIGH};
        auto cfg_view = cfg.view();

        CHECK(cfg.empty());
        CHECK(cfg.speed() == usb::speed::HIGH);

        cfg.append(serial.config_entry(cfg.speed(), usb::endpoint::address(0x01),
                                       usb::endpoint::address(0x81), usb::endpoint::address(0x8f)));
        CHECK(!cfg.empty());
        cfg_view = cfg.view();
        CHECK(cfg_view.interfaces().count() == 2);
        CHECK(cfg_view.endpoints().count() == 3);

        cfg.append(hid_kb.config_entry(cfg.speed(), usb::endpoint::address(0x82), 1,
                                       usb::endpoint::address(0x02), 1));
        CHECK(!cfg.empty());
        cfg_view = cfg.view();
        CHECK(cfg_view.interfaces().count() == 3);
        CHECK(cfg_view.endpoints().count() == 5);

        cfg.append(dfu_runtime.config_entry());
        CHECK(!cfg.empty());
        cfg_view = cfg.view();
        CHECK(cfg_view.interfaces().count() == 4);
        CHECK(cfg_view.endpoints().count() == 5);

        cfg.remove(hid_kb);
        CHECK(!cfg.empty());
        cfg_view = cfg.view();
        CHECK(cfg_view.interfaces().count() == 3);
        CHECK(cfg_view.endpoints().count() == 3);

        cfg.remove(serial);
        CHECK(!cfg.empty());
        cfg_view = cfg.view();
        CHECK(cfg_view.interfaces().count() == 1);
        CHECK(cfg_view.endpoints().count() == 0);

        cfg.clear();
        CHECK(cfg.empty());
    };

    TEST_CASE("removing functions with endpoints")
    {
        constexpr auto config_header = header(power::bus(500, remote_wakeup));
        static test::acm_serial serial{};
        static usb::df::hid::function hid_kb{simple_keyboard::instance(),
                                             usb::hid::boot_protocol_mode::KEYBOARD};
        static dfu::runtime_function dfu_runtime{"dfu", [] {}};

        builder<> cfg{config_header, usb::speed::HIGH};
        auto cfg_view = cfg.view();

        // removing a function followed by another function with endpoints
        cfg.emplace(serial, cfg.speed(), usb::endpoint::address(0x01), usb::endpoint::address(0x81),
                    usb::endpoint::address(0x8f));
        cfg.emplace(hid_kb, cfg.speed(), usb::endpoint::address(0x82), 1,
                    usb::endpoint::address(0x02), 1);
        cfg.emplace(dfu_runtime);
        cfg_view = cfg.view();
        CHECK(cfg_view.interfaces().count() == 4);
        CHECK(cfg_view.endpoints().count() == 5);

        CHECK(cfg.remove(serial));
        cfg_view = cfg.view();
        CHECK(cfg_view.interfaces().count() == 2);
        CHECK(cfg_view.endpoints().count() == 2);
        CHECK(&cfg_view.interfaces()[0].function() == &hid_kb);
        CHECK(cfg_view.interfaces()[0].endpoints().count() == 2);
        CHECK(cfg_view.interfaces()[0].endpoints()[0].address() == 0x82);
        CHECK(cfg_view.interfaces()[0].endpoints()[1].address() == 0x02);
        CHECK(&cfg_view.interfaces()[1].function() == &dfu_runtime);
        CHECK(!cfg.remove(serial));

        // removing the last function, which has endpoints
        cfg.clear();
        cfg.emplace(serial, cfg.speed(), usb::endpoint::address(0x01), usb::endpoint::address(0x81),
                    usb::endpoint::address(0x8f));
        cfg.emplace(hid_kb, cfg.speed(), usb::endpoint::address(0x82), 1,
                    usb::endpoint::address(0x02), 1);
        CHECK(cfg.remove(hid_kb));
        cfg_view = cfg.view();
        CHECK(cfg_view.interfaces().count() == 2);
        CHECK(cfg_view.endpoints().count() == 3);
        CHECK(&cfg_view.interfaces()[1].function() == &serial);
        CHECK(cfg_view.interfaces()[1].endpoints().count() == 2);
        CHECK(cfg_view.interfaces()[1].endpoints()[1].address() == 0x81);

        CHECK(cfg.remove(serial));
        CHECK(cfg.empty());
    };

    TEST_CASE("power and descriptor mapping")
    {
        constexpr auto p_bus = power::bus(500, remote_wakeup);
        CHECK(p_bus.valid());
        CHECK(!p_bus.self_powered());
        CHECK(p_bus.remote_wakeup());
        CHECK(p_bus.max_power_mA() == 500);
        CHECK(p_bus.desc_max_power() == 250);
        CHECK(p_bus.desc_attributes() == (0x80 | 0x20));

        constexpr auto p_self = power::self(remote_wakeup);
        CHECK(p_self.self_powered());
        CHECK(p_self.remote_wakeup());
        CHECK(p_self.max_power_mA() == 0);
        CHECK(p_self.desc_max_power() == 0);
        CHECK(p_self.desc_attributes() == (0x80 | 0x40 | 0x20));

        constexpr auto p_shared = power::shared(250);
        CHECK(p_shared.self_powered());
        CHECK(!p_shared.remote_wakeup());
        CHECK(p_shared.max_power_mA() == 250);
        CHECK(p_shared.desc_max_power() == 125);
        CHECK(p_shared.desc_attributes() == (0x80 | 0x40));
    };

    TEST_CASE("configuration api coverage")
    {
        static dummy_function f0{};
        static dummy_function f1{};

        const auto if0 = interface(f0, 0, 1, 7);
        const auto if1 = interface(f1, 1, 0, 3);

        const auto chunk0 = to_elements({element(if0), element(endpoint(bulk_ep(0x81))),
                                         element(endpoint(bulk_ep(0x01), true))});
        const auto chunk1 = to_elements({element(if1), element(endpoint(bulk_ep(0x82)))});

        const auto joined = join_elements(chunk0, chunk1);
        CHECK(joined.size() == 5);

        constexpr auto cfg_header = header(power::shared(250, remote_wakeup), "cfg");
        const auto cfg = make_config(cfg_header, chunk0, chunk1);
        const auto cfg_view = view(cfg);

        CHECK(cfg_view.valid());
        CHECK(cfg_view == view(cfg));
        CHECK(cfg_view.info().config_size() == cfg.size() - 1);
        CHECK(cfg_view.info().name() == cfg_header.name());
        CHECK(cfg_view.info().max_power_mA() == 250);
        CHECK(cfg_view.info().self_powered());
        CHECK(cfg_view.info().remote_wakeup());

        CHECK(cfg_view.interfaces().count() == 2);
        CHECK(cfg_view.interfaces().count([](const interface& iface) { return iface.primary(); }) ==
              1);
        CHECK(cfg_view.interfaces().reverse().size() == cfg.size() - 1);
        CHECK(cfg_view.endpoints().count() == 3);
        CHECK(cfg_view.active_endpoints().count() == 2);

        const auto& iface0 = cfg_view.interfaces()[0];
        CHECK(iface0.valid());
        CHECK(&iface0.function() == &f0);
        CHECK(iface0.primary());
        CHECK(iface0.function_index() == 0);
        CHECK(iface0.alt_setting_count() == 2);

        const auto& iface1_view = cfg_view.interfaces()[1];
        CHECK(iface1_view.valid());
        CHECK(&iface1_view.function() == &f1);
        CHECK(!iface1_view.primary());
        CHECK(iface1_view.function_index() == 1);
        CHECK(iface1_view.alt_setting_count() == 1);

        CHECK(iface0.endpoints().count() == 2);
        CHECK(iface0.endpoints()[0].address() == usb::endpoint::address(0x81));
        CHECK(!iface0.endpoints()[0].unused());
        CHECK(iface0.endpoints()[1].address() == usb::endpoint::address(0x01));
        CHECK(iface0.endpoints()[1].unused());
        CHECK(&iface0.endpoints()[0].interface() == &iface0);

        CHECK(iface1_view.endpoints().count() == 1);
        CHECK(iface1_view.endpoints()[0].address() == usb::endpoint::address(0x82));
        CHECK(&iface1_view.endpoints()[0].interface() == &iface1_view);

        const auto& ep82 = cfg_view.endpoints().at(usb::endpoint::address(0x82));
        CHECK(ep82.valid());
        CHECK(ep82.address() == usb::endpoint::address(0x82));
        const auto ep82_index = cfg_view.endpoints().indexof(ep82);
        CHECK(cfg_view.endpoints()[ep82_index].address() == usb::endpoint::address(0x82));
        CHECK(!cfg_view.endpoints().at(usb::endpoint::address(0x8F)).valid());

        size_t reverse_iface_count = 0;
        for (const auto& iface : cfg_view.interfaces().reverse())
        {
            (void)iface;
            reverse_iface_count++;
        }
        CHECK(reverse_iface_count == 2);

        const auto cfg2 = make_config(header(power::bus(100), "cfg2"), chunk1);
        const auto cfg_list = make_config_list(cfg, cfg2);
        const auto list = view_list(cfg_list);
        CHECK(list.size() == 2);
        CHECK(!list.empty());

        const std::array<view, 3> view_arr = {view(cfg), view(cfg2), view()};
        const auto list_from_views = view_list(view_arr);
        CHECK(list_from_views.size() == 2);
    };
    TEST_CASE("endpoint element packing")
    {
        using usb::endpoint::address;
        // bulk: full speed, high speed, high speed OUT with a NAK rate, IN with an interval
        CHECK(round_trips(ep_desc::bulk(address(0x01), 64)));
        CHECK(round_trips(ep_desc::bulk(address(0x81), 64)));
        CHECK(round_trips(ep_desc::bulk(address(0x02), 512)));
        CHECK(round_trips(ep_desc::bulk(address(0x02), 512, 1)));
        CHECK(round_trips(ep_desc::bulk(address(0x02), 512, 255)));
        CHECK(round_trips(ep_desc::bulk(address(0x8f), 8, 7)));
        CHECK(round_trips(ep_desc::bulk(address(0x03), usb::speed::HIGH, true)));
        CHECK(round_trips(ep_desc::bulk(address(0x83), usb::speed::FULL)));
        // interrupt: full speed intervals, high speed exponent and mult
        CHECK(round_trips(ep_desc::interrupt(address(0x81), 8, 1)));
        CHECK(round_trips(ep_desc::interrupt(address(0x81), 64, 255)));
        CHECK(round_trips(ep_desc::interrupt(address(0x01), 1024, 16)));
        CHECK(round_trips(ep_desc::interrupt(address(0x82), 1024 | (1U << 11U), 1)));
        CHECK(round_trips(ep_desc::interrupt(address(0x82), 1024 | (2U << 11U), 4)));
        CHECK(round_trips(ep_desc::interrupt(address(0x8e), 2047, 0)));
        // isochronous: full speed, high speed with mult, every bInterval
        for (uint8_t interval = 1; interval <= 16; interval++)
        {
            CHECK(iso_round_trips(iso_ep(0x01, 1023, interval)));
            CHECK(iso_round_trips(iso_ep(0x81, 1024 | (2U << 11U), interval)));
            CHECK(iso_round_trips(iso_ep(0x8f, 0, interval)));
        }
        CHECK(iso_round_trips(iso_ep(0x85, 1024 | (1U << 11U), 4)));
        // the unused flag
        CHECK(round_trips(ep_desc::interrupt(address(0x8f), 10, 128), true));
        CHECK(round_trips(ep_desc::bulk(address(0x01), 64), true));

        {
            const config::endpoint ep{ep_desc::bulk(address(0x02), 512, 1)};
            CHECK(ep.packet_size() == 512);
            CHECK(ep.additional_transactions() == 0);
            CHECK(ep.address().direction() == usb::direction::OUT);
            CHECK(ep.address().number() == 2);
        }
        {
            static plain_values_stream stream{};
            const config::endpoint ep{iso_ep(0x83, 1024 | (2U << 11U), 4), stream};
            CHECK(ep.packet_size() == 1024);
            CHECK(ep.additional_transactions() == 2);
            CHECK(ep.interval() == 4);
            CHECK(ep.address().direction() == usb::direction::IN);
        }
    };

    TEST_CASE("stream endpoint element packing")
    {
        using usb::endpoint::address;
        static dummy_stream stream{};

        // bulk OUT with a NAK rate
        {
            const auto desc = ep_desc::bulk(address(0x02), 512, 1);
            const config::endpoint ep{desc, stream};
            CHECK(ep.valid());
            CHECK(ep.is_stream());
            CHECK(!ep.unused());
            CHECK(ep.stream() == &stream);
            CHECK(ep.address() == address(0x02));
            CHECK((ep.type() == usb::endpoint::type::BULK));
            CHECK(ep.packet_size() == 512);
            CHECK(ep.max_packet_size() == 512);
            CHECK(ep.interval() == 1);
            auto expected = desc;
            CHECK(desc_bytes(ep.descriptor()) == desc_bytes(expected));
            // a bulk endpoint's stream packet size applies, its iso attributes don't
            CHECK(desc_bytes(ep.descriptor(4)) == desc_bytes(expected));
            expected.wMaxPacketSize = 256;
            CHECK(desc_bytes(ep.descriptor(2)) == desc_bytes(expected));
        }
        // bulk IN, full speed
        {
            const auto desc = ep_desc::bulk(address(0x81), 64);
            const config::endpoint ep{desc, stream};
            CHECK(ep.is_stream());
            CHECK(desc_bytes(ep.descriptor()) == desc_bytes(desc));
            static plain_values_stream plain_values{};
            const config::endpoint ep2{desc, plain_values};
            CHECK(desc_bytes(ep2.descriptor(3)) == desc_bytes(desc));
        }
        // isochronous: the element holds the largest packet size and the interval; the stream
        // supplies each setting's packet size and attributes, which the element ignores
        {
            auto desc = ep_desc::isochronous(address(0x83), 1024 | (2U << 11U),
                                             usb::endpoint::isochronous::sync::ADAPTIVE,
                                             usb::endpoint::isochronous::usage::DATA);
            desc.bInterval = 4;
            const config::endpoint ep{desc, stream};
            CHECK(ep.is_stream());
            CHECK((ep.type() == usb::endpoint::type::ISOCHRONOUS));
            CHECK(ep.packet_size() == 1024);
            CHECK(ep.additional_transactions() == 2);
            CHECK(ep.interval() == 4);
            CHECK(desc_bytes(ep.descriptor()) == desc_bytes(iso_ep(0x83, 1024 | (2U << 11U), 4)));

            auto setting0 = iso_ep(0x83, 0, 4);
            CHECK(desc_bytes(ep.descriptor(0)) == desc_bytes(setting0));
            auto setting2 = ep_desc::isochronous(address(0x83), 512,
                                                 usb::endpoint::isochronous::sync::ASYNCHRONOUS,
                                                 usb::endpoint::isochronous::usage::DATA);
            setting2.bInterval = 4;
            CHECK(desc_bytes(ep.descriptor(2)) == desc_bytes(setting2));
            auto setting4 = setting2;
            setting4.wMaxPacketSize = 1024 | (1U << 11U);
            CHECK(desc_bytes(ep.descriptor(4)) == desc_bytes(setting4));
        }

        // the interval and the additional transactions of the descriptor helper
        for (uint8_t additional = 0; additional <= 2; additional++)
        {
            static plain_values_stream plain_values{};
            const auto desc = config::endpoint::isochronous(
                address(0x83), 1024, usb::endpoint::isochronous::sync::NONE,
                usb::endpoint::isochronous::usage::DATA, 4, additional);
            const config::endpoint ep{desc, plain_values};
            CHECK(ep.packet_size() == 1024);
            CHECK(ep.additional_transactions() == additional);
            CHECK(ep.interval() == 4);
            CHECK(desc_bytes(ep.descriptor()) == desc_bytes(desc));
            CHECK(desc_bytes(ep.descriptor(1)) == desc_bytes(desc));
        }

        {
            const config::endpoint plain{ep_desc::bulk(address(0x05), 64)};
            CHECK(!plain.is_stream());
            CHECK(plain.stream() == nullptr);
            CHECK(desc_bytes(plain.descriptor(3)) == desc_bytes(ep_desc::bulk(address(0x05), 64)));
        }

#ifndef NDEBUG
        // interrupt endpoints can't be streamed
        CHECK(test::aborts(
            []
            {
                const config::endpoint ep{ep_desc::interrupt(address(0x81), 8, 1), stream};
                std::ignore = ep;
            }));
        CHECK(!test::aborts(
            []
            {
                const config::endpoint ep{ep_desc::bulk(address(0x81), 8), stream};
                std::ignore = ep;
            }));
        // the NAK rate of a streamed bulk endpoint is 0 or 1
        CHECK(test::aborts(
            []
            {
                const config::endpoint ep{ep_desc::bulk(address(0x01), 512, 2), stream};
                std::ignore = ep;
            }));
#endif
    };

    TEST_CASE("views of mixed plain and stream endpoints")
    {
        static dummy_function f0{};
        static dummy_function f1{};
        static dummy_stream s_out{};
        static dummy_stream s_in{};
        using usb::endpoint::address;

        const auto if0 = interface(f0, 0, 2);
        const auto if1 = interface(f1, 1);
        const auto cfg = make_config(
            header(power::bus(100)),
            to_elements({element(if0), element(endpoint(ep_desc::bulk(address(0x01), 64), s_out)),
                         element(endpoint(bulk_ep(0x81))),
                         element(endpoint(iso_ep(0x82, 1023, 1), s_in)),
                         element(endpoint(ep_desc::interrupt(address(0x83), 8, 1), true))}),
            to_elements({element(if1), element(endpoint(bulk_ep(0x02), s_out)),
                         element(endpoint(bulk_ep(0x84)))}));
        const auto cfg_view = view(cfg);

        CHECK(cfg_view.interfaces().count() == 2);
        CHECK(cfg_view.endpoints().count() == 6);
        CHECK(cfg_view.active_endpoints().count() == 5);
        CHECK(cfg_view.endpoints().count([](const endpoint& ep) { return ep.is_stream(); }) == 3);
        size_t reversed = 0;
        for (const auto& ep : cfg_view.endpoints().reverse())
        {
            std::ignore = ep;
            reversed++;
        }
        CHECK(reversed == 6);

        const auto& iface0 = cfg_view.interfaces()[0];
        const auto& iface1 = cfg_view.interfaces()[1];
        CHECK(&iface0.function() == &f0);
        CHECK(&iface1.function() == &f1);
        CHECK(iface0.endpoints().count() == 4);
        CHECK(iface1.endpoints().count() == 2);
        CHECK(iface0.endpoints()[0].is_stream());
        CHECK(iface0.endpoints()[0].stream() == &s_out);
        CHECK(!iface0.endpoints()[1].is_stream());
        CHECK(iface0.endpoints()[2].stream() == &s_in);
        CHECK(iface0.endpoints()[3].unused());
        CHECK(iface1.endpoints()[0].stream() == &s_out);

        // the address lookup and the interface lookup find stream elements
        for (const uint8_t addr : std::initializer_list<uint8_t>{0x01, 0x81, 0x82, 0x83})
        {
            const auto& ep = cfg_view.endpoints().at(address(addr));
            CHECK(ep.valid());
            CHECK(ep.address() == address(addr));
            CHECK(&ep.interface() == &iface0);
        }
        for (const uint8_t addr : std::initializer_list<uint8_t>{0x02, 0x84})
        {
            const auto& ep = cfg_view.endpoints().at(address(addr));
            CHECK(ep.valid());
            CHECK(&ep.interface() == &iface1);
        }
        CHECK(cfg_view.endpoints().at(address(0x82)).is_stream());
        CHECK(!cfg_view.endpoints().at(address(0x84)).is_stream());
        CHECK(!cfg_view.endpoints().at(address(0x85)).valid());
        const auto& ep02 = cfg_view.endpoints().at(address(0x02));
        CHECK(cfg_view.endpoints()[cfg_view.endpoints().indexof(ep02)].is_stream());

        // the active endpoints are the ones the MAC allocates
        size_t active_streams = 0;
        for (const auto& ep : cfg_view.active_endpoints())
        {
            CHECK(ep.address() != address(0x83));
            if (ep.is_stream())
            {
                active_streams++;
            }
        }
        CHECK(active_streams == 3);
    };
};
