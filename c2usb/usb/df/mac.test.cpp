// SPDX-License-Identifier: MPL-2.0
#include "usb/df/mac.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>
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

std::string hex(uint8_t value)
{
    constexpr std::array<char, 16> digits{'0', '1', '2', '3', '4', '5', '6', '7',
                                          '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    return {digits[value >> 4U], digits[value & 0xfU]};
}

std::string outcome(const transfer& t)
{
    if (t.success())
    {
        return "ok";
    }
    return t.cancelled() ? "cancelled" : "stall";
}

/// @brief  A port that holds the enqueued transfers until the test completes them, and reports
///         their cancellations synchronously, as the MCUX port does.
class fake_mac : public usb::df::mac
{
  public:
    struct pending
    {
        address addr;
        transfer xfer;
    };

    /// @brief  Completes the oldest pending transfer of the endpoint.
    bool complete(address addr, uint16_t size)
    {
        auto it =
            std::ranges::find_if(pending_, [addr](const pending& p) { return p.addr == addr; });
        if (it == pending_.end())
        {
            return false;
        }
        auto t = transfer(it->xfer.data(), size, transfer::outcome::SUCCESS, it->xfer.endpoint());
        pending_.erase(it);
        ep_transfer_complete(addr, t);
        return true;
    }
    [[nodiscard]] size_t pending_count(address addr) const
    {
        return static_cast<size_t>(
            std::ranges::count_if(pending_, [addr](const pending& p) { return p.addr == addr; }));
    }
    /// @brief  Takes the oldest pending transfer of the endpoint without reporting it, to report
    ///         it later, e.g. after a configuration change.
    transfer take(address addr)
    {
        auto it =
            std::ranges::find_if(pending_, [addr](const pending& p) { return p.addr == addr; });
        auto t = it->xfer;
        pending_.erase(it);
        return t;
    }
    void report(address addr, const transfer& t) { ep_transfer_complete(addr, t); }
    void drop(address addr) { ep_transfer_dropped(addr); }
    [[nodiscard]] bool claimed(address addr) const { return ep_is_claimed(addr); }

    std::vector<ep_desc> enabled_; // NOLINT(*-non-private-member-variables-in-classes)

  private:
    bool ep_enable(const ep_desc& desc) override
    {
        events().push_back("enable " + hex(desc.address()));
        enabled_.push_back(desc);
        return true;
    }
    usb::result ep_disable(address addr) override
    {
        events().push_back("disable " + hex(addr));
        cancel(addr);
        return usb::result::ok;
    }
    usb::result ep_enqueue(const transfer& xfer) override
    {
        auto addr = ep_handle_to_address(xfer.endpoint());
        events().push_back("enqueue " + hex(addr));
        pending_.push_back({addr, xfer});
        return usb::result::ok;
    }
    usb::result ep_dequeue(address addr) override
    {
        cancel(addr);
        return usb::result::ok;
    }
    usb::result ep_halt(address addr, bool stall) override
    {
        if (stall and ep_is_claimed(addr))
        {
            events().push_back("halt dequeue " + hex(addr));
            cancel(addr);
        }
        return usb::result::ok;
    }
    void cancel(address addr)
    {
        while (pending_count(addr) > 0)
        {
            auto t = take(addr);
            ep_transfer_complete(addr,
                                 transfer(t.data(), 0, transfer::outcome::CANCELLED, t.endpoint()));
        }
    }

    std::vector<pending> pending_;
};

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

    void attach(usb::df::mac& m, ep_handle eph, uint8_t alt_setting) override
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

    TEST_CASE("direct transfers are rejected on a streamed endpoint")
    {
        fixture f;
        f.configure();
        events().clear();
        CHECK((f.func.receive(0) == result::operation_not_permitted));
        CHECK((f.func.send(1) == result::operation_not_permitted));
        CHECK(f.mac.pending_count(STREAM_OUT) == 0);
        CHECK(f.mac.pending_count(STREAM_IN) == 0);
        // the rejection left no claim: the stream submits, and the plain endpoint sends, twice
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

    TEST_CASE("a stream can only submit on a streamed endpoint")
    {
        fixture f;
        f.configure();
        // what a stream would submit with the plain endpoint's handle
        struct rogue : usb::df::stream::base
        {
            void attach(usb::df::mac&, ep_handle, uint8_t) override {}
            void detach() override {}
            void complete(const transfer&) override {}
            [[nodiscard]] bool in_flight() const override { return false; }
            static result try_submit(usb::df::mac& m, ep_handle eph)
            {
                return submit(m, transfer(eph, nullptr, 0));
            }
        };
        CHECK((rogue::try_submit(f.mac, f.func.handle(2)) == result::operation_not_permitted));
        CHECK(f.mac.pending_count(PLAIN_IN) == 0);
        f.deconfigure();
    };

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
};
