// SPDX-License-Identifier: MPL-2.0
#include "usb/df/function.hpp"
#include <array>
#include <cstdint>
#include <vector>
#include "acm_fixture.hpp"
#include "fake_mac.hpp"
#include "test_framework.hpp"
#include "usb/control.hpp"
#include "usb/df/config.hpp"
#include "usb/df/config_factory.hpp"
#include "usb/df/device.hpp"
#include "usb/df/message.hpp"
#include "usb/df/stream/base.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
#include "usb/product_info.hpp"
#include "usb/speeds.hpp"
#include "usb/standard/descriptors.hpp"
#include "usb/standard/requests.hpp"

namespace
{
using usb::df::ep_handle;
using usb::endpoint::address;
using ep_desc = usb::standard::descriptor::endpoint;
using usb::control::request;

constexpr address OUT_EP{0x01};
constexpr address IN_EP{0x81};
constexpr address NOTIFY_EP{0x82};

/// @brief  Class requests of an endpoint, as UAC1 sets the sampling frequency.
constexpr usb::control::request_id SET_CUR{usb::direction::OUT, request::type::CLASS,
                                           request::recipient::ENDPOINT, uint8_t(0x01)};
constexpr usb::control::request_id GET_CUR{usb::direction::IN, request::type::CLASS,
                                           request::recipient::ENDPOINT, uint8_t(0x81)};

/// @brief  A function with an OUT and an IN endpoint, that doesn't specialize the endpoint
///         requests.
class plain_function : public usb::df::function
{
  public:
    plain_function()
        : usb::df::function(0)
    {}

    void describe_config(const usb::df::config::interface&, uint8_t,
                         usb::df::buffer&) const override
    {}
    [[nodiscard]] ep_handle handle(size_t index) const { return ephs_[index]; }

  private:
    void enable(const usb::df::config::interface& iface, uint8_t) override
    {
        open_eps(iface.endpoints(), ephs_);
    }
    void disable(const usb::df::config::interface&) override { close_eps(ephs_); }

    std::array<ep_handle, 2> ephs_{};
};

/// @brief  A function that specializes the endpoint requests.
class special_function final : public plain_function
{
  public:
    using plain_function::halt_change;
    void handle_control_request(usb::df::message& msg, ep_handle eph) override
    {
        using namespace usb::standard::endpoint;
        last_eph = eph;
        change = halt_change::NONE;
        switch (msg.request())
        {
        case SET_CUR:
            value.assign(msg.data().begin(), msg.data().end());
            return msg.confirm();

        case GET_CUR:
            return msg.send_data(value);

        case SET_FEATURE:
            if (refuse_halt)
            {
                return msg.reject();
            }
            break;

        case CLEAR_FEATURE:
            if (keep_halted)
            {
                return msg.confirm();
            }
            break;

        default:
            break;
        }
        change = handle_std_ep_request(msg, eph);
    }

    [[nodiscard]] bool reported(halt_change expected) const { return change == expected; }

    // NOLINTBEGIN(*-non-private-member-variables-in-classes)
    bool refuse_halt{};
    bool keep_halted{};
    ep_handle last_eph;
    halt_change change{};
    std::vector<uint8_t> value;
    // NOLINTEND(*-non-private-member-variables-in-classes)
};

/// @brief  A stream that never transfers.
class idle_stream final : public usb::df::stream::base
{
  public:
    void attach(usb::df::mac&, ep_handle, const usb::df::config::endpoint&, uint8_t) override {}
    void detach() override {}
    void complete(const usb::df::transfer&) override {}
    [[nodiscard]] bool in_flight() const override { return false; }
};

/// @brief  A function with an isochronous (streamed), a bulk and an interrupt endpoint.
class mixed_function final : public usb::df::function
{
  public:
    mixed_function()
        : usb::df::function(0)
    {}

    void describe_config(const usb::df::config::interface&, uint8_t,
                         usb::df::buffer&) const override
    {}
    [[nodiscard]] ep_handle handle(size_t index) const { return ephs_[index]; }

  private:
    void enable(const usb::df::config::interface& iface, uint8_t) override
    {
        const auto eps = iface.endpoints();
        ephs_[0] = open_stream(eps[0]);
        ephs_[1] = open_ep(eps[1]);
        ephs_[2] = open_ep(eps[2]);
    }
    void disable(const usb::df::config::interface&) override
    {
        close_stream(ephs_[0]);
        close_ep(ephs_[1]);
        close_ep(ephs_[2]);
    }

    std::array<ep_handle, 3> ephs_{};
};

/// @brief  The device with its function configured by the host, over the fake port.
struct host
{
    alignas(std::uintptr_t) std::array<uint8_t, 128> control_buffer{};
    test::fake_mac mac;
    usb::product_info info{0x1234, 0x5678, usb::version("1.0")};
    usb::df::device_instance<usb::speeds(usb::speed::FULL)> device{mac, info};

    explicit host(usb::df::config::view cfg)
    {
        mac.set_control_buffer(control_buffer);
        device.set_config(cfg);
        device.open();
        mac.reset();
        set_configuration(1);
    }
    ~host() { set_configuration(0); }
    host(const host&) = delete;
    host& operator=(const host&) = delete;
    host(host&&) = delete;
    host& operator=(host&&) = delete;

    void set_configuration(uint8_t index)
    {
        CHECK(mac.control({usb::standard::device::SET_CONFIGURATION, index}).has_value());
    }
    /// @return true if the request is accepted
    bool set_halt(address addr, bool halt, uint16_t feature = 0)
    {
        using namespace usb::standard::endpoint;
        return mac.control({halt ? SET_FEATURE : CLEAR_FEATURE, feature, uint8_t(addr)})
            .has_value();
    }
    /// @return the endpoint's status, or -1 if the request is stalled
    int status(address addr)
    {
        const auto reply = mac.control({usb::standard::endpoint::GET_STATUS, 0, uint8_t(addr), 2});
        return (reply.has_value() and (reply->size() == 2)) ? ((*reply)[1] << 8) | (*reply)[0] : -1;
    }
};

auto make_config(usb::df::function& func)
{
    return usb::df::config::make_config(
        usb::df::config::header(usb::df::config::power::bus(100)),
        usb::df::config::to_elements({usb::df::config::interface(func),
                                      usb::df::config::endpoint(ep_desc::bulk(OUT_EP, 64)),
                                      usb::df::config::endpoint(ep_desc::bulk(IN_EP, 64))}));
}

} // namespace

SUITE(usb_df_function_endpoint_requests)
{
    TEST_CASE("the default handles the standard requests, and rejects the rest")
    {
        plain_function func;
        const auto cfg = make_config(func);
        host h{cfg};

        CHECK(h.status(IN_EP) == 0);
        CHECK(h.set_halt(IN_EP, true));
        CHECK(h.status(IN_EP) == 1);
        // only the addressed endpoint is halted
        CHECK(h.status(OUT_EP) == 0);
        CHECK(h.set_halt(IN_EP, false));
        CHECK(h.status(IN_EP) == 0);

        // an unknown feature changes nothing
        CHECK(not h.set_halt(IN_EP, true, 1));
        CHECK(h.status(IN_EP) == 0);
        // a change that the port can't apply
        h.mac.halt_result = usb::result::io_error;
        CHECK(not h.set_halt(IN_EP, true));
        h.mac.halt_result = usb::result::ok;

        CHECK(not h.mac.control({usb::standard::endpoint::SYNCH_FRAME, 0, uint8_t(IN_EP), 2}));
        CHECK(not h.mac.control({GET_CUR, 0x100, uint8_t(IN_EP), 3}));
        CHECK(not h.mac.control({SET_CUR, 0x100, uint8_t(IN_EP), 3}, {1, 2, 3}));
    };

    TEST_CASE("isochronous endpoints reject the halt requests")
    {
        idle_stream stream;
        mixed_function func;
        const auto cfg = usb::df::config::make_config(
            usb::df::config::header(usb::df::config::power::bus(100)),
            usb::df::config::to_elements(
                {usb::df::config::interface(func),
                 usb::df::config::endpoint(
                     ep_desc::isochronous(IN_EP, 64, usb::endpoint::isochronous::sync::NONE,
                                          usb::endpoint::isochronous::usage::DATA),
                     stream),
                 usb::df::config::endpoint(ep_desc::bulk(OUT_EP, 64)),
                 usb::df::config::endpoint(ep_desc::interrupt(NOTIFY_EP, 8, 1))}));
        host h{cfg};
        CHECK(func.handle(0).valid());

        CHECK(not h.set_halt(IN_EP, true));
        CHECK(h.status(IN_EP) == 0);
        CHECK(not h.set_halt(IN_EP, false));
        CHECK(h.status(IN_EP) == 0);
        CHECK(h.mac.halt_calls == 0U);

        // the other types can be halted
        for (const auto addr : {OUT_EP, NOTIFY_EP})
        {
            CHECK(h.set_halt(addr, true));
            CHECK(h.status(addr) == 1);
            CHECK(h.set_halt(addr, false));
            CHECK(h.status(addr) == 0);
        }
        CHECK(h.mac.halt_calls == 4U);
    };

    TEST_CASE("the standard handler returns the halt change of the host")
    {
        special_function func;
        const auto cfg = make_config(func);
        host h{cfg};

        CHECK(h.set_halt(IN_EP, true));
        CHECK(func.last_eph == func.handle(1));
        CHECK(func.reported(special_function::halt_change::SET));
        CHECK(h.set_halt(IN_EP, false));
        CHECK(func.reported(special_function::halt_change::CLEARED));
        // also if it was in that state already
        CHECK(h.set_halt(OUT_EP, false));
        CHECK(func.last_eph == func.handle(0));
        CHECK(func.reported(special_function::halt_change::CLEARED));

        // nothing was set
        CHECK(h.status(IN_EP) == 0);
        CHECK(func.reported(special_function::halt_change::NONE));
        CHECK(not h.set_halt(IN_EP, false, 1));
        CHECK(func.reported(special_function::halt_change::NONE));
        h.mac.halt_result = usb::result::io_error;
        CHECK(not h.set_halt(IN_EP, false));
        CHECK(func.reported(special_function::halt_change::NONE));
    };

    TEST_CASE("an override refuses a halt")
    {
        special_function func;
        const auto cfg = make_config(func);
        host h{cfg};

        func.refuse_halt = true;
        CHECK(not h.set_halt(IN_EP, true));
        CHECK(h.status(IN_EP) == 0);
    };

    TEST_CASE("an override accepts a clear, but keeps the endpoint halted")
    {
        special_function func;
        const auto cfg = make_config(func);
        host h{cfg};

        CHECK(h.set_halt(IN_EP, true));
        func.keep_halted = true;
        CHECK(h.set_halt(IN_EP, false));
        CHECK(h.status(IN_EP) == 1);
        func.keep_halted = false;
        CHECK(h.set_halt(IN_EP, false));
        CHECK(h.status(IN_EP) == 0);
    };

    TEST_CASE("an override handles class requests")
    {
        special_function func;
        const auto cfg = make_config(func);
        host h{cfg};

        const std::vector<uint8_t> rate{0x80, 0xBB, 0x00};
        CHECK(h.mac.control({SET_CUR, 0x100, uint8_t(OUT_EP), 3}, rate).has_value());
        CHECK(func.last_eph == func.handle(0));
        CHECK(func.value == rate);
        const auto reply = h.mac.control({GET_CUR, 0x100, uint8_t(OUT_EP), 3});
        CHECK(reply.has_value() and (*reply == rate));
    };

    TEST_CASE("CDC-ACM resumes its streams once a halt is cleared")
    {
        test::acm_serial acm;
        const auto cfg = usb::df::config::make_config(
            usb::df::config::header(usb::df::config::power::bus(100)),
            acm.config_entry(usb::speed::FULL, OUT_EP, IN_EP, NOTIFY_EP));
        host h{cfg};
        CHECK(h.mac.pending_count(OUT_EP) == 1U);

        // the halt aborts the reception, which isn't restarted before the clear
        CHECK(h.set_halt(OUT_EP, true));
        CHECK(h.mac.pending_count(OUT_EP) == 0U);
        CHECK(h.status(OUT_EP) == 1);
        CHECK(h.mac.pending_count(OUT_EP) == 0U);
        // nor by a clear that fails
        h.mac.halt_result = usb::result::io_error;
        CHECK(not h.set_halt(OUT_EP, false));
        CHECK(h.mac.pending_count(OUT_EP) == 0U);
        h.mac.halt_result = usb::result::ok;

        CHECK(h.set_halt(OUT_EP, false));
        CHECK(h.mac.pending_count(OUT_EP) == 1U);
        // clearing it again doesn't receive twice
        CHECK(h.set_halt(OUT_EP, false));
        CHECK(h.mac.pending_count(OUT_EP) == 1U);
    };
};
