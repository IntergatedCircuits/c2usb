// SPDX-License-Identifier: MPL-2.0
#include "usb/df/vendor/iso_loopback.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>
#include "fake_mac.hpp"
#include "test_framework.hpp"
#include "usb/df/config.hpp"
#include "usb/df/config_factory.hpp"
#include "usb/df/device.hpp"
#include "usb/endpoint.hpp"
#include "usb/product_info.hpp"
#include "usb/speeds.hpp"
#include "usb/standard/requests.hpp"

namespace
{
using usb::df::loopback::iso_function_base;
using usb::df::loopback::packet_queue;
using usb::endpoint::address;
using bytes = std::vector<uint8_t>;

constexpr address OUT_EP{0x01};
constexpr address IN_EP{0x81};
constexpr uint16_t MPS = 64;

struct host
{
    alignas(std::uintptr_t) std::array<uint8_t, 256> control_buffer{};
    test::fake_mac mac;
    usb::product_info info{0x1234, 0x5678, usb::version("1.0")};
    usb::df::device_instance<usb::speeds(usb::speed::FULL)> device{mac, info};
    usb::df::loopback::iso_function<MPS> func;
    usb::df::config::elements<5> cfg{
        usb::df::config::make_config(usb::df::config::header(usb::df::config::power::bus(100)),
                                     func.config_entry(OUT_EP, IN_EP, MPS))};

    host()
    {
        mac.set_control_buffer(control_buffer);
        device.set_config(cfg);
        device.open();
        mac.reset();
        CHECK(set_configuration(1));
    }
    ~host() { set_configuration(0); }
    host(const host&) = delete;
    host& operator=(const host&) = delete;
    host(host&&) = delete;
    host& operator=(host&&) = delete;

    bool set_configuration(uint8_t index)
    {
        return mac.control({usb::standard::device::SET_CONFIGURATION, index}).has_value();
    }
    bool set_interface(uint8_t alt)
    {
        return mac.control({usb::standard::interface::SET_INTERFACE, alt, uint8_t(0)}).has_value();
    }
    int get_interface()
    {
        const auto reply = mac.control({usb::standard::interface::GET_INTERFACE, 0, uint8_t(0), 1});
        return (reply and (reply->size() == 1)) ? (*reply)[0] : -1;
    }
    bool write(const bytes& data)
    {
        const auto t = mac.peek(OUT_EP);
        if (not t or (data.size() > t->size()))
        {
            return false;
        }
        std::ranges::copy(data, t->data());
        return mac.complete(OUT_EP, static_cast<uint16_t>(data.size()));
    }
    bytes read()
    {
        const auto t = mac.peek(IN_EP);
        bytes data;
        if (t)
        {
            data.assign(t->data(), t->data() + t->size());
            mac.complete(IN_EP);
        }
        return data;
    }
};

} // namespace

SUITE(iso_loopback)
{
    TEST_CASE("the descriptors: no endpoint in setting 0, a packet size for each other one")
    {
        host h;
        const auto desc = h.mac.control(
            {usb::standard::device::GET_DESCRIPTOR, uint16_t(0x0200), uint16_t(0), uint16_t(255)});
        CHECK(desc.has_value());
        struct setting
        {
            uint8_t alt;
            uint8_t endpoints;
            std::vector<uint16_t> sizes;
            bool operator==(const setting&) const = default;
        };
        std::vector<setting> settings;
        for (size_t i = 0; i < desc->size(); i += (*desc)[i])
        {
            const auto* d = desc->data() + i;
            if (d[1] == 4)
            {
                settings.push_back({d[3], d[4], {}});
            }
            else if (d[1] == 5)
            {
                CHECK((d[3] & 3) == 1);
                CHECK(d[6] == 1);
                settings.back().sizes.push_back(static_cast<uint16_t>(d[4] | (d[5] << 8)));
            }
        }
        CHECK((settings == std::vector<setting>{
                               {0, 0, {}}, {1, 2, {16, 16}}, {2, 2, {32, 32}}, {3, 2, {64, 64}}}));
    };

    TEST_CASE("the packet sizes of a high bandwidth element")
    {
        usb::df::loopback::iso_function<3072, 1> func;
        const auto cfg =
            usb::df::config::make_config(usb::df::config::header(usb::df::config::power::bus(100)),
                                         func.config_entry(OUT_EP, IN_EP, 1024, 1, 2));
        const auto view = usb::df::config::view(cfg);
        const auto& ep = view.interfaces()[0].endpoints()[0];
        CHECK(iso_function_base::max_packet_size(ep, 0) == 0U);
        CHECK(iso_function_base::max_packet_size(ep, 1) == 256U);
        CHECK(iso_function_base::max_packet_size(ep, 2) == 512U);
        CHECK(iso_function_base::max_packet_size(ep, 3) == (1024U | (2U << 11U)));
    };

    TEST_CASE("the settings are selected by the host")
    {
        host h;
        CHECK(h.get_interface() == 0);
        CHECK(h.mac.pending_count(OUT_EP) == 0U);
        for (uint8_t alt = 0; alt <= iso_function_base::ALT_SETTINGS; ++alt)
        {
            CHECK(h.set_interface(alt));
            CHECK(h.get_interface() == alt);
            CHECK(h.mac.pending_count(OUT_EP) == size_t(alt != 0));
            CHECK(h.mac.pending_count(IN_EP) == size_t(alt != 0));
        }
        CHECK(not h.set_interface(4));
        CHECK(h.set_configuration(1));
        CHECK(h.get_interface() == 0);
        CHECK(not h.func.out().in_flight());
    };

    TEST_CASE("the packets are sent back in order, with their size")
    {
        host h;
        for (uint8_t alt = 1; alt <= 3; ++alt)
        {
            CHECK(h.set_interface(alt));
            const size_t limit = size_t{8} << alt;
            // filled at the opening
            CHECK(h.read().empty());
            CHECK(h.read().empty());
            std::vector<bytes> received;
            for (uint8_t i = 0; i < 50; ++i)
            {
                CHECK(h.write(bytes(1 + (i % limit), i)));
                if (const auto data = h.read(); not data.empty())
                {
                    received.push_back(data);
                }
            }
            for (unsigned i = 0; i < 2; ++i)
            {
                received.push_back(h.read());
            }
            CHECK(received.size() == 50U);
            for (uint8_t i = 0; i < received.size(); ++i)
            {
                CHECK((received[i] == bytes(1 + (i % limit), i)));
            }
        }
        CHECK(h.func.dropped() == 0U);
    };

    TEST_CASE("a full queue drops the packet, and a new setting starts empty")
    {
        host h;
        CHECK(h.set_interface(3));
        for (uint8_t i = 1; i <= 6; ++i)
        {
            CHECK(h.write(bytes(MPS, i)));
        }
        CHECK(h.func.dropped() == 2U);
        CHECK(h.set_interface(1));
        for (unsigned i = 0; i < 4; ++i)
        {
            CHECK(h.read().empty());
        }
        CHECK(h.write({7}));
        CHECK(h.read().empty());
        CHECK(h.read().empty());
        CHECK((h.read() == bytes{7}));
    };

    TEST_CASE("a SOF restarts the streams after a failed submit")
    {
        host h;
        h.mac.enqueue_result = usb::result::not_enough_memory;
        CHECK(h.set_interface(1));
        h.mac.sof_event();
        CHECK(not h.func.in().in_flight());
        h.mac.enqueue_result = usb::result::ok;
        h.mac.sof_event();
        CHECK(h.func.in().in_flight());
        CHECK(h.func.out().in_flight());
        h.mac.sof_event();
        CHECK(h.mac.pending_count(IN_EP) == 1U);
        CHECK(h.mac.pending_count(OUT_EP) == 1U);
    };

    TEST_CASE("the queue keeps the order and the sizes, and rejects what doesn't fit")
    {
        std::array<packet_queue::size_type, 4> sizes{};
        std::array<uint8_t, 4 * 8> data{};
        packet_queue queue{sizes, data};
        CHECK(not queue.push(bytes(9)));
        for (uint8_t i = 0; i < 100; ++i)
        {
            for (uint8_t j = 0; j < 3; ++j)
            {
                CHECK(queue.push(bytes(1U + ((i + j) % 8U), j)));
            }
            CHECK(not queue.push(bytes(1)));
            for (uint8_t j = 0; j < 3; ++j)
            {
                bytes packet(8);
                packet.resize(queue.pop(packet));
                CHECK((packet == bytes(1U + ((i + j) % 8U), j)));
            }
            CHECK(queue.pop(data) == 0U);
        }
    };
};
