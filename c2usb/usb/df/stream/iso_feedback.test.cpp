// SPDX-License-Identifier: MPL-2.0
#include "usb/df/stream/iso_feedback.hpp"
#include <array>
#include <cstdint>
#include <vector>
#include "fake_mac.hpp"
#include "test_framework.hpp"
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/config_factory.hpp"
#include "usb/df/function.hpp"
#include "usb/endpoint.hpp"

namespace
{
using usb::df::stream::iso_feedback;
using usb::endpoint::address;
using bytes = std::vector<uint8_t>;

constexpr address FB_EP{0x82};

static_assert(iso_feedback::nominal(48000, usb::speed::FULL) == (48U << 16U));
static_assert(iso_feedback::nominal(48000, usb::speed::HIGH) == (6U << 16U));
static_assert(iso_feedback::nominal(44100, usb::speed::FULL) == 0x2C199AU);
static_assert(iso_feedback::packet_size(usb::speed::FULL) == 3);
static_assert(iso_feedback::packet_size(usb::speed::FULL, true) == 4);
static_assert(iso_feedback::packet_size(usb::speed::HIGH) == 4);

class feedback_function final : public usb::df::function
{
  public:
    feedback_function()
        : usb::df::function(0)
    {}
    void describe_config(const usb::df::config::interface&, uint8_t,
                         usb::df::buffer&) const override
    {}

  private:
    void enable(const usb::df::config::interface& iface, uint8_t alt) override
    {
        open_streams(iface.endpoints(), ephs_, alt);
    }
    void disable(const usb::df::config::interface&) override { close_streams(ephs_); }

    std::array<usb::df::ep_handle, 1> ephs_{};
};

struct fixture
{
    test::fake_mac mac;
    iso_feedback feedback;
    feedback_function func;
    usb::df::config::elements<4> standard{make(usb::speed::FULL, false)};
    usb::df::config::elements<4> windows{make(usb::speed::FULL, true)};
    usb::df::config::elements<4> high_speed{make(usb::speed::HIGH, false)};

    usb::df::config::elements<4> make(usb::speed speed, bool ms)
    {
        return usb::df::config::make_config(
            usb::df::config::header(usb::df::config::power::bus(100)),
            usb::df::config::to_elements(
                {usb::df::config::interface(func),
                 usb::df::config::endpoint(iso_feedback::descriptor(FB_EP, speed, 1, ms),
                                           feedback)}));
    }
    void configure(const usb::df::config::elements<4>& cfg)
    {
        const auto view = usb::df::config::view(cfg);
        mac.set_config(view);
        func.init(view.interfaces()[0], &mac);
    }
    void deconfigure(const usb::df::config::elements<4>& cfg)
    {
        const auto view = usb::df::config::view(cfg);
        func.deinit(view.interfaces()[0]);
        mac.set_config({});
    }
    bytes read()
    {
        const auto t = mac.peek(FB_EP);
        CHECK(t.has_value());
        bytes data(t->data(), t->data() + t->size());
        CHECK(mac.complete(FB_EP));
        return data;
    }
};

} // namespace

SUITE(iso_feedback)
{
    TEST_CASE("the packet size of the configuration selects the format")
    {
        fixture f;
        f.feedback.set(0x2C199A); // 44.1 samples
        f.configure(f.standard);
        CHECK((f.read() == bytes{0x66, 0x06, 0x0B}));
        f.deconfigure(f.standard);
        f.configure(f.windows);
        CHECK((f.read() == bytes{0x9A, 0x19, 0x2C, 0x00}));
        f.deconfigure(f.windows);
        f.configure(f.high_speed);
        CHECK((f.read() == bytes{0x9A, 0x19, 0x2C, 0x00}));
        f.deconfigure(f.high_speed);
        f.configure(f.standard);
        CHECK((f.read() == bytes{0x66, 0x06, 0x0B}));
        f.deconfigure(f.standard);
    };

    TEST_CASE("the endpoint is described as a feedback endpoint")
    {
        fixture f;
        f.configure(f.standard);
        f.deconfigure(f.standard);
        f.configure(f.windows);
        f.deconfigure(f.windows);
        CHECK(f.mac.enabled_.size() == 2U);
        for (const auto& desc : f.mac.enabled_)
        {
            CHECK(desc.address() == FB_EP);
            CHECK((desc.type() == usb::endpoint::type::ISOCHRONOUS));
            CHECK((desc.usage() == usb::endpoint::isochronous::usage::FEEDBACK));
            CHECK((desc.synchronization() == usb::endpoint::isochronous::sync::NONE));
            CHECK(desc.interval() == 1U);
        }
        CHECK(f.mac.enabled_[0].max_packet_size() == 3U);
        CHECK(f.mac.enabled_[1].max_packet_size() == 4U);
    };

    TEST_CASE("ZLPs are sent until there's a value, then it's repeated until it changes")
    {
        fixture f;
        f.configure(f.standard);
        CHECK(f.read().empty());
        f.feedback.set(48U << 16U);
        // queued before
        CHECK(f.read().empty());
        CHECK(f.read().empty());
        for (int i = 0; i < 10; ++i)
        {
            CHECK((f.read() == bytes{0x00, 0x00, 0x0C}));
        }
        f.feedback.set((48U << 16U) + 4);
        CHECK((f.read() == bytes{0x00, 0x00, 0x0C}));
        CHECK((f.read() == bytes{0x00, 0x00, 0x0C}));
        CHECK((f.read() == bytes{0x01, 0x00, 0x0C}));
        CHECK(f.feedback.underruns() == 0U);
        f.deconfigure(f.standard);
        CHECK(not f.feedback.in_flight());
    };
};
