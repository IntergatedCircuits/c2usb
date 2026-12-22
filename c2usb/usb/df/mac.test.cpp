// SPDX-License-Identifier: MPL-2.0
#include "usb/df/mac.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include "death_test.hpp"
#include "fake_mac.hpp"
#include "test_framework.hpp"
#include "usb/df/config.hpp"
#include "usb/df/config_factory.hpp"
#include "usb/df/function.hpp"
#include "usb/df/stream/base.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
#include "usb/standard/descriptors.hpp"

namespace
{
using usb::df::ep_handle;
using usb::df::transfer;
using ep_desc = usb::standard::descriptor::endpoint;
using usb::endpoint::address;

/// @brief  The order of the calls that the MAC makes, across the port, the function and the
///         stream, as text.
std::vector<std::string>& events()
{
    static std::vector<std::string> log;
    return log;
}

std::string outcome(const transfer& t)
{
    if (t.success())
    {
        return "ok";
    }
    return t.cancelled() ? "cancelled" : "stall";
}

using test::fake_mac;
using test::hex;

/// @brief  A stream that records the MAC's calls, and resubmits from its completions while
///         told to.
class loop_stream : public usb::df::stream::base
{
  public:
    explicit loop_stream(const char* name)
        : name_(name)
    {}

    usb::result start()
    {
        in_flight_++;
        auto res = submit(*mac_, transfer(eph_, buffer_.data(),
                                          static_cast<transfer::size_type>(buffer_.size())));
        if (res != usb::result::ok)
        {
            in_flight_--;
        }
        return res;
    }
    void set_resubmit(bool resubmit) { resubmit_ = resubmit; }
    [[nodiscard]] ep_handle handle() const { return eph_; }
    [[nodiscard]] usb::df::mac* attached_mac() const { return mac_; }
    [[nodiscard]] uint8_t alt_setting() const { return alt_setting_; }
    [[nodiscard]] unsigned completions() const { return completions_; }
    [[nodiscard]] bool in_flight() const override { return in_flight_ > 0; }

    void attach(usb::df::mac& m, ep_handle eph, const usb::df::config::endpoint&,
                uint8_t alt_setting) override
    {
        events().push_back(std::string("attach ") + name_);
        mac_ = &m;
        eph_ = eph;
        alt_setting_ = alt_setting;
    }
    void detach() override
    {
        events().push_back(std::string("detach ") + name_);
        mac_ = nullptr;
        eph_ = {};
    }
    void complete(const transfer& t) override
    {
        events().push_back(std::string("complete ") + name_ + " " + outcome(t));
        completions_++;
        in_flight_--;
        if (resubmit_)
        {
            last_resubmit_ = start();
        }
    }
    [[nodiscard]] usb::result last_resubmit() const { return last_resubmit_; }

    [[nodiscard]] uint16_t max_packet_size(const usb::df::config::endpoint& ep,
                                           uint8_t alt_setting) const override
    {
        return static_cast<uint16_t>(ep.packet_size() >> (alt_setting == 0 ? 0U : 1U));
    }

  private:
    const char* name_;
    usb::df::mac* mac_{};
    ep_handle eph_{};
    uint8_t alt_setting_{};
    unsigned completions_{};
    int in_flight_{};
    bool resubmit_{};
    usb::result last_resubmit_{usb::result::ok};
    std::array<uint8_t, 64> buffer_{};
};

/// @brief  A function with a streamed OUT, a streamed IN and a plain IN endpoint.
class stream_function : public usb::df::function
{
  public:
    stream_function()
        : usb::df::function(0)
    {}

    void describe_config(const usb::df::config::interface&, uint8_t,
                         usb::df::buffer&) const override
    {}

    void ep_callback(const transfer& t) override
    {
        events().push_back("callback " + hex(usb::df::mac::ep_handle_to_address(t.endpoint())) +
                           " " + outcome(t));
    }

    usb::result send(size_t index, uint16_t size = 8)
    {
        return send_ep(ephs_[index], std::span<const uint8_t>(data_.data(), size));
    }
    usb::result receive(size_t index) { return receive_ep(ephs_[index], data_); }
    usb::result cancel(size_t index) { return cancel_ep(ephs_[index]); }
    usb::result stall(size_t index, bool stall) { return stall_ep(ephs_[index], stall); }
    [[nodiscard]] ep_handle handle(size_t index) const { return ephs_[index]; }
    void set_alt_setting(uint8_t alt) { alt_ = alt; }

  private:
    void enable(const usb::df::config::interface& iface, uint8_t) override
    {
        const auto eps = iface.endpoints();
        ephs_[0] = open_stream(eps[0], alt_);
        ephs_[1] = open_stream(eps[1], alt_);
        ephs_[2] = open_ep(eps[2]);
    }
    void disable(const usb::df::config::interface&) override
    {
        close_stream(ephs_[0]);
        close_stream(ephs_[1]);
        close_ep(ephs_[2]);
    }

    std::array<ep_handle, 3> ephs_{};
    std::array<uint8_t, 64> data_{};
    uint8_t alt_{};
};

constexpr address STREAM_OUT{0x01};
constexpr address STREAM_IN{0x81};
constexpr address PLAIN_IN{0x82};

struct fixture
{
    fake_mac mac;
    stream_function func;
    loop_stream out{"out"};
    loop_stream in{"in"};
    usb::df::config::elements<6> cfg;

    fixture()
        : cfg(usb::df::config::make_config(
              usb::df::config::header(usb::df::config::power::bus(100)),
              usb::df::config::to_elements(
                  {usb::df::config::interface(func),
                   usb::df::config::endpoint(ep_desc::bulk(STREAM_OUT, 512, 1), out),
                   usb::df::config::endpoint(ep_desc::bulk(STREAM_IN, 512), in),
                   usb::df::config::endpoint(ep_desc::bulk(PLAIN_IN, 64))})))
    {
        events().clear();
        mac.log = [](const std::string& text)
        {
            events().push_back(text);
        };
    }

    void configure(uint8_t alt_setting = 0)
    {
        func.set_alt_setting(alt_setting);
        const auto cfg_view = usb::df::config::view(cfg);
        mac.set_config(cfg_view);
        func.init(cfg_view.interfaces()[0], &mac);
    }
    void deconfigure()
    {
        const auto cfg_view = usb::df::config::view(cfg);
        func.deinit(cfg_view.interfaces()[0]);
        mac.set_config({});
    }
};

/// @brief  A function with a single endpoint, opened according to its config element.
class single_ep_function final : public usb::df::function
{
  public:
    single_ep_function()
        : usb::df::function(0)
    {}

    void describe_config(const usb::df::config::interface&, uint8_t,
                         usb::df::buffer&) const override
    {}
    usb::result send() { return send_ep(ephs_[0], data_); }
    usb::result stall(bool stall) { return stall_ep(ephs_[0], stall); }
    [[nodiscard]] ep_handle handle() const { return ephs_[0]; }

  private:
    void enable(const usb::df::config::interface& iface, uint8_t) override
    {
        const auto eps = iface.endpoints();
        streamed_ = eps[0].is_stream();
        streamed_ ? open_streams(eps, ephs_) : open_eps(eps, ephs_);
    }
    void disable(const usb::df::config::interface&) override
    {
        streamed_ ? close_streams(ephs_) : close_eps(ephs_);
    }

    std::array<ep_handle, 1> ephs_{};
    std::array<uint8_t, 8> data_{};
    bool streamed_{};
};

struct single_ep_fixture
{
    fake_mac mac;
    single_ep_function func;
    usb::df::config::elements<4> cfg;

    explicit single_ep_fixture(const usb::df::config::endpoint& ep)
        : cfg(usb::df::config::make_config(
              usb::df::config::header(usb::df::config::power::bus(100)),
              usb::df::config::to_elements({usb::df::config::interface(func), ep})))
    {
        events().clear();
        mac.log = [](const std::string& text)
        {
            events().push_back(text);
        };
        const auto cfg_view = usb::df::config::view(cfg);
        mac.set_config(cfg_view);
        func.init(cfg_view.interfaces()[0], &mac);
    }
    ~single_ep_fixture()
    {
        const auto cfg_view = usb::df::config::view(cfg);
        func.deinit(cfg_view.interfaces()[0]);
        mac.set_config({});
    }
    single_ep_fixture(const single_ep_fixture&) = delete;
    single_ep_fixture& operator=(const single_ep_fixture&) = delete;
    single_ep_fixture(single_ep_fixture&&) = delete;
    single_ep_fixture& operator=(single_ep_fixture&&) = delete;
};

constexpr ep_desc iso_desc(address addr)
{
    return ep_desc::isochronous(addr, 64, usb::endpoint::isochronous::sync::NONE,
                                usb::endpoint::isochronous::usage::DATA);
}

bool events_are(std::initializer_list<const char*> expected)
{
    const bool same = std::ranges::equal(events(), expected, [](const std::string& a, const char* b)
                                         { return a == b; });
    events().clear();
    return same;
}

} // namespace

SUITE(usb_df_mac_stream)
{
    using usb::result;

    TEST_CASE("open attaches with the setting's packet size, close detaches")
    {
        fixture f;
        f.configure(1);
        CHECK(events_are({"enable 01", "attach out", "enable 81", "attach in", "enable 82"}));
        CHECK(f.mac.enabled_.size() == 3);
        // the stream halves the packet size in setting 1, and keeps the bulk OUT NAK rate
        CHECK(f.mac.enabled_[0].wMaxPacketSize == 256);
        CHECK(f.mac.enabled_[0].bInterval == 1);
        CHECK(f.mac.enabled_[2].wMaxPacketSize == 64);
        CHECK(f.out.attached_mac() == &f.mac);
        CHECK(f.out.handle() == f.func.handle(0));
        CHECK(f.out.alt_setting() == 1);
        CHECK(f.in.handle() == f.func.handle(1));

        f.deconfigure();
        CHECK(events_are({"disable 01", "detach out", "disable 81", "detach in", "disable 82"}));
        CHECK(f.out.attached_mac() == nullptr);
    };

    TEST_CASE("completions reach the stream, not the function")
    {
        fixture f;
        f.configure();
        events().clear();
        CHECK((f.out.start() == result::ok));
        CHECK((f.in.start() == result::ok));
        CHECK(f.mac.claimed(STREAM_OUT));
        CHECK(f.mac.complete(STREAM_OUT, 10));
        CHECK(f.mac.complete(STREAM_IN, 64));
        CHECK(!f.mac.claimed(STREAM_OUT));
        CHECK(events_are({"enqueue 01", "enqueue 81", "complete out ok", "complete in ok"}));

        // a stream that resubmits from its completion
        f.out.set_resubmit(true);
        CHECK((f.out.start() == result::ok));
        CHECK(f.mac.complete(STREAM_OUT, 1));
        CHECK((f.out.last_resubmit() == result::ok));
        CHECK(f.mac.pending_count(STREAM_OUT) == 1);
        f.out.set_resubmit(false);
        CHECK(f.mac.complete(STREAM_OUT, 1));
        // the resubmission is enqueued within the completion
        CHECK(events_are({"enqueue 01", "complete out ok", "enqueue 01", "complete out ok"}));
        f.deconfigure();
    };

    TEST_CASE("a stream and direct transfers on their own endpoints")
    {
        fixture f;
        f.configure();
        events().clear();
#ifndef NDEBUG
        // a direct transfer on a streamed endpoint
        CHECK(test::aborts([&] { std::ignore = f.func.receive(0); }));
        CHECK(test::aborts([&] { std::ignore = f.func.send(1); }));
#endif
        CHECK((f.in.start() == result::ok));
        CHECK((f.func.send(2) == result::ok));
        CHECK((f.func.send(2) == result::device_or_resource_busy));
        CHECK(f.mac.complete(PLAIN_IN, 8));
        CHECK((f.func.send(2) == result::ok));
        CHECK(f.mac.complete(STREAM_IN, 8));
        CHECK(f.mac.complete(PLAIN_IN, 8));
        CHECK(events_are({"enqueue 81", "enqueue 82", "callback 82 ok", "enqueue 82",
                          "complete in ok", "callback 82 ok"}));
        f.deconfigure();
    };

#ifndef NDEBUG
    TEST_CASE("a stream can only submit on a streamed endpoint")
    {
        fixture f;
        f.configure();
        // what a stream would submit with the plain endpoint's handle
        struct rogue : usb::df::stream::base
        {
            void attach(usb::df::mac&, ep_handle, const usb::df::config::endpoint&,
                        uint8_t) override
            {}
            void detach() override {}
            void complete(const transfer&) override {}
            [[nodiscard]] bool in_flight() const override { return false; }
            static result try_submit(usb::df::mac& m, ep_handle eph)
            {
                return submit(m, transfer(eph, nullptr, 0));
            }
        };
        CHECK(test::aborts([&] { std::ignore = rogue::try_submit(f.mac, f.func.handle(2)); }));
        f.deconfigure();
    };
#endif

    TEST_CASE("cancel and close deliver the cancellations to the attached stream")
    {
        fixture f;
        f.configure();
        CHECK((f.out.start() == result::ok));
        events().clear();
        CHECK((f.func.cancel(0) == result::ok));
        CHECK(events_are({"complete out cancelled"}));
        CHECK(!f.mac.claimed(STREAM_OUT));

        CHECK((f.out.start() == result::ok));
        CHECK((f.in.start() == result::ok));
        // a resubmission from the close's cancellation is refused: the endpoint is closed
        f.out.set_resubmit(true);
        events().clear();
        f.deconfigure();
        CHECK((f.out.last_resubmit() == result::connection_reset));
        CHECK(events_are({"disable 01", "complete out cancelled", "detach out", "disable 81",
                          "complete in cancelled", "detach in", "disable 82"}));
        CHECK(f.out.completions() == 2);
    };

    TEST_CASE("halt aborts a stream's transfer in flight")
    {
        fixture f;
        f.configure();
        events().clear();
        // idle: nothing to abort
        CHECK((f.func.stall(1, true) == result::ok));
        CHECK((f.func.stall(1, false) == result::ok));
        CHECK((f.in.start() == result::ok));
        CHECK((f.func.stall(1, true) == result::ok));
        CHECK(events_are({"enqueue 81", "halt dequeue 81", "complete in cancelled"}));
        CHECK(!f.mac.claimed(STREAM_IN));
        f.deconfigure();
    };

    TEST_CASE("a stream's transfer of a previous configuration is dropped")
    {
        fixture f;
        f.configure();
        CHECK((f.out.start() == result::ok));
        // the port reports it only after the reconfiguration, e.g. a late submitter's
        const auto late = f.mac.take(STREAM_OUT);
        f.deconfigure();
        f.configure();
        events().clear();
        f.mac.report(STREAM_OUT, late);
        // neither the stream nor the function is told
        CHECK(events().empty());
        // and the endpoints work: the reopened stream, and the plain one, with its claim
        f.mac.drop(STREAM_OUT);
        CHECK((f.func.send(2) == result::ok));
        CHECK((f.func.send(2) == result::device_or_resource_busy));
        CHECK((f.out.start() == result::ok));
        CHECK(f.mac.complete(STREAM_OUT, 4));
        CHECK(f.mac.complete(PLAIN_IN, 4));
        CHECK(events_are({"enqueue 82", "enqueue 01", "complete out ok", "callback 82 ok"}));
        f.deconfigure();
    };

#ifndef NDEBUG
    TEST_CASE("only the allowed endpoint variants are opened")
    {
        CHECK(test::aborts([] { const single_ep_fixture f{iso_desc(PLAIN_IN)}; }));

        // the MAC's own check, as the element's constructor asserts for an interrupt endpoint
        loop_stream in{"in"};
        single_ep_fixture f{{ep_desc::bulk(STREAM_IN, 64), in}};
        CHECK(test::aborts([&]
                           { std::ignore = f.mac.ep_open(ep_desc::interrupt(STREAM_IN, 64, 1)); }));
    };
#endif

    TEST_CASE("a streamed isochronous endpoint")
    {
        loop_stream in{"in"};
        single_ep_fixture f{{iso_desc(STREAM_IN), in}};
        CHECK(f.func.handle().valid());
        CHECK(events_are({"enable 81", "attach in"}));
#ifndef NDEBUG
        CHECK(test::aborts([&] { std::ignore = f.func.send(); }));
        CHECK(test::aborts([&] { std::ignore = f.func.stall(true); }));
        CHECK(test::aborts([&] { std::ignore = f.func.stall(false); }));
#endif
    };
};

SUITE(usb_df_mac_sof)
{
    TEST_CASE("SOFs reach the functions of the interfaces that request them")
    {
        class sof_function final : public usb::df::function
        {
          public:
            sof_function()
                : usb::df::function(0)
            {}
            void describe_config(const usb::df::config::interface&, uint8_t,
                                 usb::df::buffer&) const override
            {}
            void sof_callback(const usb::df::config::interface& iface, uint32_t ticks) override
            {
                calls.emplace_back(&iface, ticks);
            }

            std::vector<std::pair<const usb::df::config::interface*, uint32_t>> calls;
        };
        fake_mac mac;
        sof_function func;
        sof_function silent;
        const auto cfg = usb::df::config::make_config(
            usb::df::config::header(usb::df::config::power::bus(100)),
            usb::df::config::to_elements({usb::df::config::interface(func, 0, 0, true)}),
            usb::df::config::to_elements({usb::df::config::interface(silent)}));
        const auto view = usb::df::config::view(cfg);
        const auto called = [&](std::initializer_list<uint32_t> expected)
        {
            return std::ranges::equal(func.calls, expected,
                                      [&](const auto& call, uint32_t ticks)
                                      {
                                          return (call.first == &view.interfaces()[0]) and
                                                 (call.second == ticks);
                                      }) and
                   silent.calls.empty();
        };

        mac.sof_event(1);
        CHECK(called({}));
        mac.set_config(view);
        mac.sof_event(2);
        mac.sof_event(5);
        CHECK(called({2, 5}));
        mac.set_config({});
        mac.sof_event(6);
        CHECK(called({2, 5}));
    };

    TEST_CASE("a function forwards the SOFs to its open streams")
    {
        class sof_stream final : public usb::df::stream::base
        {
          public:
            void attach(usb::df::mac&, ep_handle, const usb::df::config::endpoint&,
                        uint8_t) override
            {}
            void detach() override {}
            void complete(const transfer&) override {}
            [[nodiscard]] bool in_flight() const override { return false; }
            void sof_callback(uint32_t ticks) override { calls.push_back(ticks); }

            std::vector<uint32_t> calls;
        };
        class forwarding_function final : public usb::df::function
        {
          public:
            forwarding_function()
                : usb::df::function(0)
            {}
            void describe_config(const usb::df::config::interface&, uint8_t,
                                 usb::df::buffer&) const override
            {}
            void sof_callback(const usb::df::config::interface& iface, uint32_t ticks) override
            {
                forward_sof(iface, ticks);
            }

          private:
            void enable(const usb::df::config::interface& iface, uint8_t) override
            {
                open_streams(iface.endpoints(), ephs_);
            }
            void disable(const usb::df::config::interface&) override { close_streams(ephs_); }

            std::array<ep_handle, 1> ephs_{};
        };
        fake_mac mac;
        sof_stream stream;
        forwarding_function func;
        const auto cfg = usb::df::config::make_config(
            usb::df::config::header(usb::df::config::power::bus(100)),
            usb::df::config::to_elements({usb::df::config::interface(func, 0, 0, true),
                                          usb::df::config::endpoint(iso_desc(STREAM_IN), stream)}));
        const auto view = usb::df::config::view(cfg);

        mac.set_config(view);
        mac.sof_event(1);
        CHECK(stream.calls.empty());
        func.init(view.interfaces()[0], &mac);
        mac.sof_event(2);
        mac.sof_event(5);
        CHECK((stream.calls == std::vector<uint32_t>{2, 5}));
        func.deinit(view.interfaces()[0]);
        mac.sof_event(6);
        CHECK(stream.calls.size() == 2U);
        mac.set_config({});
    };
};
