// SPDX-License-Identifier: MPL-2.0
#include "usb/df/stream/iso.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include "death_test.hpp"
#include "fake_mac.hpp"
#include "test_framework.hpp"
#include "usb/df/config.hpp"
#include "usb/df/config_factory.hpp"
#include "usb/df/function.hpp"
#include "usb/df/stream/iso_in.hpp"
#include "usb/df/stream/iso_out.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
#include "usb/standard/descriptors.hpp"

namespace
{
using usb::result;
using usb::df::ep_handle;
using usb::df::transfer;
using usb::df::stream::iso;
using usb::endpoint::address;
using ep_desc = usb::standard::descriptor::endpoint;
using outcome = transfer::outcome;
using events = std::vector<std::string>;
using bytes = std::vector<uint8_t>;

constexpr address OUT_EP{0x01};
constexpr address IN_EP{0x81};
constexpr size_t SMALL = 8;
constexpr size_t LARGE = 16;
/// The element's size, in setting 3: high bandwidth, 3 transactions of 1024 bytes.
constexpr size_t HUGE = 3072;
constexpr uint8_t ALT_SETTINGS = 3;

uint16_t setting_mps(const usb::df::config::endpoint& ep, uint8_t alt)
{
    constexpr std::array<uint16_t, ALT_SETTINGS> sizes{0, SMALL, LARGE};
    return (alt < sizes.size()) ? sizes[alt] : ep.max_packet_size();
}

/// @brief  The parts that the owners of both directions share.
struct owner
{
    // NOLINTBEGIN(*-non-private-member-variables-in-classes)
    events* log{};
    unsigned depth{}; // of the callback nesting
    unsigned max_depth{};
    const uint8_t* held{}; // the buffer in the callback
    std::function<void()> in_callback;
    // NOLINTEND(*-non-private-member-variables-in-classes)

    void enter(const char* name, const uint8_t* data)
    {
        if (log != nullptr)
        {
            log->emplace_back(name);
        }
        max_depth = std::max(max_depth, ++depth);
        held = data;
        if (in_callback)
        {
            in_callback();
        }
    }
    void leave()
    {
        held = nullptr;
        --depth;
    }
};

/// @brief  Sends numbered packets.
class numbered_in final : public usb::df::stream::iso_in, public owner
{
  public:
    explicit numbered_in(const std::span<uint8_t>& memory)
        : iso_in(memory)
    {}
    // NOLINTBEGIN(*-non-private-member-variables-in-classes)
    std::optional<size_t> size; // by default the whole space
    uint8_t next{1};
    size_t last_space{};
    // NOLINTEND(*-non-private-member-variables-in-classes)

  private:
    size_type fill(const std::span<uint8_t>& space) override
    {
        last_space = space.size();
        std::ranges::fill(space, next++);
        enter("fill", space.data());
        leave();
        return static_cast<size_type>(size.value_or(space.size()));
    }
    [[nodiscard]] uint16_t max_packet_size(const usb::df::config::endpoint& ep,
                                           uint8_t alt) const override
    {
        return setting_mps(ep, alt);
    }
};

/// @brief  Keeps the received packets.
class recording_out final : public usb::df::stream::iso_out, public owner
{
  public:
    explicit recording_out(const std::span<uint8_t>& memory)
        : iso_out(memory)
    {}
    std::vector<bytes> received; // NOLINT(*-non-private-member-*)

  private:
    void consume(const std::span<const uint8_t>& data) override
    {
        enter("consume", data.data());
        // after the injected interleaving, which mustn't touch it
        received.emplace_back(data.begin(), data.end());
        leave();
    }
    [[nodiscard]] uint16_t max_packet_size(const usb::df::config::endpoint& ep,
                                           uint8_t alt) const override
    {
        return setting_mps(ep, alt);
    }
};

class iso_function final : public usb::df::function
{
  public:
    iso_function()
        : usb::df::function(0)
    {}
    void describe_config(const usb::df::config::interface&, uint8_t,
                         usb::df::buffer&) const override
    {}
    /// @brief  What SET_INTERFACE does.
    void select(const usb::df::config::interface& iface, uint8_t alt)
    {
        disable(iface);
        enable(iface, alt);
    }

  private:
    void enable(const usb::df::config::interface& iface, uint8_t alt) override
    {
        if (alt > 0)
        {
            open_streams(iface.endpoints(), ephs_, alt);
        }
    }
    void disable(const usb::df::config::interface&) override { close_streams(ephs_); }

    std::array<ep_handle, 2> ephs_{};
};

struct fixture
{
    alignas(std::uintptr_t) std::array<uint8_t, iso::memory_size(HUGE)> in_buf{};
    alignas(std::uintptr_t) std::array<uint8_t, iso::memory_size(HUGE)> out_buf{};
    events log;
    test::fake_mac mac;
    numbered_in in{in_buf};
    recording_out out{out_buf};
    iso_function func;
    usb::df::config::elements<5> cfg;
    /// The transfers that the port still has to report, though their endpoint was closed.
    std::vector<test::fake_mac::pending> unreported;
    unsigned reused{};
    bool selecting{};

    fixture()
        : cfg(usb::df::config::make_config(
              usb::df::config::header(usb::df::config::power::bus(100)),
              usb::df::config::to_elements({usb::df::config::interface(func, 0, ALT_SETTINGS),
                                            usb::df::config::endpoint(iso_desc(OUT_EP), out),
                                            usb::df::config::endpoint(iso_desc(IN_EP), in)})))
    {
        mac.on_enqueue = [this](address addr)
        {
            check_exclusive(addr);
        };
        configure();
    }
    static ep_desc iso_desc(address addr)
    {
        return ep_desc::isochronous(addr, 1024, usb::endpoint::isochronous::sync::NONE,
                                    usb::endpoint::isochronous::usage::DATA, 1, 2);
    }

    [[nodiscard]] const usb::df::config::interface& iface() const
    {
        const auto cfg_view = usb::df::config::view(cfg);
        return cfg_view.interfaces()[0];
    }
    void configure()
    {
        mac.set_config(usb::df::config::view(cfg));
        func.init(iface(), &mac);
    }
    void deconfigure()
    {
        func.deinit(iface());
        keep_late();
        mac.set_config({});
    }
    void select(uint8_t alt)
    {
        // the requests are never nested in each other
        if (not std::exchange(selecting, true))
        {
            func.select(iface(), alt);
            keep_late();
            selecting = false;
        }
    }
    /// @brief  Logs the calls from here on.
    void start_log()
    {
        log.clear();
        in.log = &log;
        out.log = &log;
        mac.log = [this](const std::string& text)
        {
            log.push_back(text);
        };
    }
    void keep_late()
    {
        for (auto& p : mac.take_late())
        {
            unreported.push_back(p);
        }
    }
    void report_late(size_t index = 0)
    {
        const auto p = unreported.at(index);
        unreported.erase(unreported.begin() + static_cast<std::ptrdiff_t>(index));
        mac.report(p.addr, transfer(p.xfer.data(), 0, outcome::CANCELLED, p.xfer.endpoint()));
    }
    /// @brief  A submitted buffer mustn't be in flight already, nor be with the owner.
    void check_exclusive(address addr)
    {
        keep_late();
        if (mac.enqueue_result != result::ok)
        {
            return;
        }
        const auto t = mac.peek(addr);
        if (not t)
        {
            return;
        }
        const auto* held = (addr == IN_EP) ? in.held : out.held;
        const bool late = std::ranges::any_of(
            unreported, [&](const auto& p)
            { return (p.xfer.data() == t->data()) and mac.ep_handle_current(p.xfer.endpoint()); });
        if (late or (held == t->data()) or (mac.pending_count(addr) != 1U))
        {
            ++reused;
        }
    }
    /// @return the first byte of the pending IN transfer, or -1
    [[nodiscard]] int armed_number() const
    {
        const auto t = mac.peek(IN_EP);
        return (t and not t->empty()) ? t->data()[0] : -1;
    }
    [[nodiscard]] int armed_size(address addr) const
    {
        const auto t = mac.peek(addr);
        return t ? t->size() : -1;
    }
    bool host_write(const bytes& data)
    {
        const auto t = mac.peek(OUT_EP);
        if (not t)
        {
            return false;
        }
        std::ranges::copy(data, t->data());
        return mac.complete(OUT_EP, static_cast<uint16_t>(data.size()));
    }
};

} // namespace

SUITE(iso_stream)
{
    TEST_CASE("IN: a completion submits the spare, then fills the completed buffer")
    {
        fixture f;
        f.start_log();
        f.select(1);
        CHECK(f.log ==
              events{"enable 01", "enqueue 01", "enable 81", "fill", "enqueue 81", "fill"});
        CHECK(f.armed_number() == 1);
        const auto* first = f.mac.peek(IN_EP)->data();

        f.log.clear();
        CHECK(f.mac.complete(IN_EP));
        CHECK((f.log == events{"enqueue 81", "fill"}));
        CHECK(f.armed_number() == 2);
        CHECK(f.mac.peek(IN_EP)->data() != first);

        // each buffer is sent in the order it was filled
        for (int i = 3; i < 100; ++i)
        {
            CHECK(f.mac.complete(IN_EP));
            CHECK(f.armed_number() == i);
        }
        CHECK(f.in.underruns() == 0U);
        CHECK(f.reused == 0U);
    };

    TEST_CASE("OUT: a completion submits the spare, then hands over the received data")
    {
        fixture f;
        f.select(1);
        f.start_log();
        CHECK(f.host_write({1, 2, 3}));
        CHECK((f.log == events{"enqueue 01", "consume"}));
        CHECK(f.host_write({4}));
        CHECK(f.host_write({5, 6, 7, 8, 9, 10, 11, 12}));
        CHECK((f.out.received == std::vector<bytes>{{1, 2, 3}, {4}, {5, 6, 7, 8, 9, 10, 11, 12}}));
        CHECK(f.out.underruns() == 0U);
        CHECK(f.reused == 0U);
    };

    TEST_CASE("IN: no data sends a ZLP")
    {
        fixture f;
        f.in.size = 0;
        f.select(1);
        CHECK(f.armed_size(IN_EP) == 0);
        f.in.size = 5;
        CHECK(f.mac.complete(IN_EP));
        CHECK(f.armed_size(IN_EP) == 0);
        CHECK(f.mac.complete(IN_EP));
        CHECK(f.armed_size(IN_EP) == 5);
        CHECK(f.mac.complete(IN_EP));
        CHECK(f.in.underruns() == 0U);
    };

    TEST_CASE("OUT: transfers without data are handed over")
    {
        fixture f;
        f.select(1);
        CHECK(f.host_write({}));
        CHECK(f.host_write({1}));
        CHECK((f.out.received == std::vector<bytes>{{}, {1}}));
    };

    TEST_CASE("each alternate setting has its own packet size")
    {
        fixture f;
        for (const auto& [alt, size] : std::array<std::pair<uint8_t, size_t>, 4>{
                 {{1, SMALL}, {2, LARGE}, {3, HUGE}, {1, SMALL}}})
        {
            f.select(alt);
            CHECK(f.in.last_space == size);
            CHECK(f.armed_size(IN_EP) == static_cast<int>(size));
            CHECK(f.armed_size(OUT_EP) == static_cast<int>(size));
            const auto& desc = f.mac.enabled_.back();
            CHECK(desc.max_packet_size() == ((alt == 3) ? (1024U | (2U << 11U)) : size));
            CHECK(f.mac.complete(IN_EP));
            CHECK(f.host_write(bytes(size, 0x55)));
            CHECK(f.out.received.back().size() == size);
            CHECK(f.armed_size(IN_EP) == static_cast<int>(size));
            CHECK(f.armed_size(OUT_EP) == static_cast<int>(size));
        }
        f.select(0);
        CHECK(not f.in.in_flight());
        CHECK(not f.out.in_flight());
        CHECK(f.mac.pending_count(IN_EP) == 0U);
    };

    TEST_CASE("fill() can't exceed the limit of the alternate setting")
    {
        fixture f;
        f.in.size = HUGE;
        f.select(1);
        CHECK(f.armed_size(IN_EP) == static_cast<int>(SMALL));
        CHECK(f.mac.complete(IN_EP));
        CHECK(f.armed_size(IN_EP) == static_cast<int>(SMALL));
    };

    TEST_CASE("a received size above the limit is cut")
    {
        fixture f;
        f.select(1);
        CHECK(f.mac.complete(OUT_EP, static_cast<uint16_t>(HUGE)));
        CHECK(f.out.received.back().size() == SMALL);
    };

#ifndef NDEBUG
    TEST_CASE("the memory must be aligned, and large enough")
    {
        alignas(std::uintptr_t) std::array<uint8_t, 4 * c2usb::USB_TRANSFER_ALIGNMENT> buf{};
        CHECK(not test::aborts([&] { numbered_in stream{buf}; }));
        CHECK(test::aborts([&] { numbered_in stream{std::span(buf).subspan(1)}; }));
        CHECK(test::aborts([&] { numbered_in stream{std::span(buf).first(buf.size() - 2)}; }));
    };
#endif
    TEST_CASE("the memory size covers whole aligned buffers")
    {
        CHECK(iso::memory_size(1) == (iso::BUFFERS * c2usb::USB_TRANSFER_ALIGNMENT));
        CHECK((iso::memory_size(1023) / iso::BUFFERS) >= 1023U);
        CHECK((iso::memory_size(1023) % (iso::BUFFERS * c2usb::USB_TRANSFER_ALIGNMENT)) == 0U);
    };
};

SUITE(iso_stream_interleavings)
{
    TEST_CASE("the owner closes the endpoint in its callback")
    {
        for (const bool late : {false, true})
        {
            fixture f;
            f.select(1);
            f.mac.late_cancellations = late;
            const auto close = [&]
            {
                f.select(0);
            };
            const auto report_all = [&]
            {
                while (not f.unreported.empty())
                {
                    f.report_late();
                }
            };
            f.out.in_callback = close;
            CHECK(f.host_write({1}));
            CHECK(f.mac.pending_count(OUT_EP) == 0U);
            CHECK(not f.out.in_flight());
            f.out.in_callback = {};
            report_all();
            f.select(2);
            f.in.in_callback = close;
            CHECK(f.mac.complete(IN_EP));
            CHECK(f.mac.pending_count(IN_EP) == 0U);
            CHECK(not f.in.in_flight());
            f.in.in_callback = {};
            report_all();

            f.select(2);
            for (const auto addr : {OUT_EP, IN_EP})
            {
                const auto* first = f.mac.peek(addr)->data();
                CHECK(f.mac.complete(addr));
                CHECK(f.mac.peek(addr)->data() != first);
                CHECK(f.armed_size(addr) == static_cast<int>(LARGE));
                CHECK(f.mac.complete(addr));
                CHECK(f.mac.peek(addr)->data() == first);
            }
            CHECK(f.in.underruns() + f.out.underruns() == 0U);
            CHECK(f.reused == 0U);
        }
    };

    TEST_CASE("random events: no buffer in use twice, no reentry, never dead")
    {
        for (unsigned seed = 0; seed < 1000; ++seed)
        {
            fixture f;
            std::minstd_rand rng{seed + 1};
            const auto chance = [&](unsigned percent)
            {
                return (rng() % 100U) < percent;
            };
            unsigned configurations = 0;

            for (unsigned step = 0; step < 300; ++step)
            {
                f.mac.late_cancellations = chance(50);
                f.mac.enqueue_result = chance(10) ? result::not_enough_memory : result::ok;
                switch (rng() % 16U)
                {
                case 0:
                    f.deconfigure();
                    // The handles repeat after 8 configurations, so a report mustn't be older, nor
                    // the last attach (docs/stream-accepted-risks.md)
                    ++configurations;
                    while (((configurations % 4U) == 0U) and not f.unreported.empty())
                    {
                        f.report_late();
                    }
                    f.configure();
                    f.select(static_cast<uint8_t>(1U + (rng() % 3U)));
                    break;
                case 1:
                case 2:
                    f.select(static_cast<uint8_t>(rng() % 4U));
                    break;
                case 3:
                    if (not f.unreported.empty())
                    {
                        f.report_late(rng() % f.unreported.size());
                    }
                    break;
                case 4:
                    f.mac.complete(chance(50) ? IN_EP : OUT_EP, 0, outcome::CANCELLED);
                    break;
                case 5:
                    f.in.resume();
                    f.out.resume();
                    break;
                default:
                    f.mac.complete(chance(50) ? IN_EP : OUT_EP);
                    break;
                }
            }
            f.mac.enqueue_result = result::ok;
            f.mac.late_cancellations = false;
            f.select(1);
            while (not f.unreported.empty())
            {
                f.report_late();
            }
            for (const auto addr : {IN_EP, OUT_EP})
            {
                // both buffers cycle again
                std::set<const uint8_t*> used;
                for (unsigned i = 0; i < 4; ++i)
                {
                    const auto t = f.mac.peek(addr);
                    CHECK(t.has_value());
                    used.insert(t.has_value() ? t->data() : nullptr);
                    f.mac.complete(addr);
                }
                CHECK(used.size() == 2U);
            }
            CHECK(f.reused == 0U) << "seed" << seed;
            CHECK(f.in.max_depth <= 1U);
            CHECK(f.out.max_depth <= 1U);
        }
    };

    TEST_CASE("the state is read while another thread dispatches")
    {
        fixture f;
        std::atomic<bool> done{};
        std::thread dispatch{[&]
                             {
                                 for (unsigned i = 0; i < 20000; ++i)
                                 {
                                     if ((i % 100U) == 0U)
                                     {
                                         f.select(static_cast<uint8_t>(1U + ((i / 100U) % 3U)));
                                     }
                                     f.mac.complete(IN_EP);
                                     f.mac.complete(OUT_EP, 0);
                                 }
                                 done = true;
                             }};
        uint32_t last = 0;
        bool monotonic = true;
        while (not done)
        {
            const auto count = f.out.underruns();
            monotonic = monotonic and (count >= last);
            last = count;
            std::ignore = f.out.in_flight();
        }
        dispatch.join();
        CHECK(monotonic);
        CHECK(f.out.underruns() == 0U);
        CHECK(f.reused == 0U);
    };
};

SUITE(iso_stream_failures)
{
    TEST_CASE("a submit that fails once is tried again after the owner's callback")
    {
        fixture f;
        f.select(1);
        f.mac.enqueue_result = result::not_enough_memory;
        f.out.in_callback = [&]
        {
            f.mac.enqueue_result = result::ok;
        };
        CHECK(f.host_write({1}));
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.out.underruns() == 1U);
    };

    TEST_CASE("a submit that keeps failing: resume() continues in order")
    {
        fixture f;
        f.select(1);
        f.mac.enqueue_result = result::not_enough_memory;
        CHECK(f.mac.complete(IN_EP));
        CHECK(not f.in.in_flight());
        CHECK(f.in.underruns() == 1U);
        f.in.resume();
        CHECK(not f.in.in_flight());

        f.mac.enqueue_result = result::ok;
        f.in.resume();
        CHECK(f.armed_number() == 2);
        f.in.resume();
        CHECK(f.mac.pending_count(IN_EP) == 1U);
        CHECK(f.mac.complete(IN_EP));
        CHECK(f.armed_number() == 3);
        CHECK(f.in.underruns() == 1U);
        CHECK(f.reused == 0U);
    };

    TEST_CASE("a submit that fails when the endpoint is opened")
    {
        fixture f;
        f.mac.enqueue_result = result::not_enough_memory;
        f.select(1);
        for (iso* s : {static_cast<iso*>(&f.in), static_cast<iso*>(&f.out)})
        {
            CHECK(not s->in_flight());
            CHECK(s->underruns() == 1U);
        }
        f.mac.enqueue_result = result::ok;
        f.in.resume();
        f.out.resume();
        CHECK(f.armed_number() == 1);
        CHECK(f.out.in_flight());
    };

    TEST_CASE("a transfer that is cancelled while the endpoint is open stops it, until resume()")
    {
        fixture f;
        f.select(1);
        CHECK(f.mac.complete(OUT_EP, 0, outcome::CANCELLED));
        CHECK(not f.out.in_flight());
        CHECK(f.out.received.empty());
        CHECK(f.out.underruns() == 1U);
        f.out.resume();
        CHECK(f.host_write({1}));
        CHECK(f.host_write({2}));
        CHECK((f.out.received == std::vector<bytes>{{1}, {2}}));

        // the packet that wasn't sent is sent first
        CHECK(f.mac.complete(IN_EP));
        CHECK(f.mac.complete(IN_EP, 0, outcome::CANCELLED));
        CHECK(not f.in.in_flight());
        for (int number = 2; number < 6; ++number)
        {
            f.in.resume();
            CHECK(f.armed_number() == number);
            CHECK(f.mac.complete(IN_EP));
        }
        CHECK(f.in.underruns() == 1U);
    };

    TEST_CASE("a close isn't a failure")
    {
        fixture f;
        f.select(1);
        f.start_log();
        f.select(0);
        CHECK((f.log == events{"disable 01", "disable 81"}));
        f.in.resume();
        f.out.resume();
        CHECK(f.log.size() == 2U);
        for (const iso* s : {static_cast<iso*>(&f.in), static_cast<iso*>(&f.out)})
        {
            CHECK(s->underruns() == 0U);
        }
    };
};

SUITE(iso_stream_late_completions)
{
    TEST_CASE("reopened before the report: runs on the other buffer until then")
    {
        fixture f;
        f.select(1);
        f.mac.late_cancellations = true;
        for (const auto addr : {OUT_EP, IN_EP})
        {
            const auto* old = f.mac.peek(addr)->data();
            f.select(2);
            CHECK(f.mac.pending_count(addr) == 1U);
            const auto* other = f.mac.peek(addr)->data();
            CHECK(other != old);
            for (unsigned i = 0; i < 3; ++i)
            {
                CHECK(f.mac.complete(addr));
                CHECK(f.mac.peek(addr)->data() == other);
            }
            const iso& stream = (addr == IN_EP) ? static_cast<iso&>(f.in) : f.out;
            CHECK(stream.underruns() == 3U);

            // the report changes nothing in flight, and gives the buffer back
            while (not f.unreported.empty())
            {
                f.report_late();
            }
            CHECK(f.mac.pending_count(addr) == 1U);
            CHECK(f.mac.peek(addr)->data() == other);
            CHECK(f.mac.complete(addr));
            CHECK(f.mac.peek(addr)->data() == old);
            CHECK(f.mac.complete(addr));
            CHECK(f.mac.peek(addr)->data() == other);
            CHECK(stream.underruns() == 3U);
        }
        CHECK(f.reused == 0U);
    };

    TEST_CASE("reopened twice before any report: starts with the first report")
    {
        fixture f;
        f.select(1);
        f.mac.late_cancellations = true;
        f.select(2);
        f.select(3);
        CHECK(f.unreported.size() == 4U);
        CHECK(not f.in.in_flight());
        CHECK(not f.out.in_flight());
        CHECK(f.in.underruns() == 1U);
        f.in.resume();
        CHECK(not f.in.in_flight());

        while (not f.unreported.empty())
        {
            f.report_late();
        }
        CHECK(f.armed_size(IN_EP) == static_cast<int>(HUGE));
        CHECK(f.armed_size(OUT_EP) == static_cast<int>(HUGE));
        CHECK(f.mac.complete(IN_EP));
        CHECK(f.host_write({1}));
        CHECK(f.in.in_flight());
        CHECK(f.out.in_flight());
        CHECK(f.reused == 0U);
    };

    TEST_CASE("reported while closed, also when the port drops it")
    {
        for (const bool dropped : {false, true})
        {
            fixture f;
            f.select(1);
            f.mac.late_cancellations = true;
            f.select(0);
            f.start_log();
            CHECK(f.unreported.size() == 2U);
            for (const auto& p : f.unreported)
            {
                dropped ? f.mac.drop(p.addr, p.xfer) : f.mac.report(p.addr, p.xfer);
            }
            f.unreported.clear();
            CHECK(f.out.received.empty());
            CHECK(f.mac.pending_count(IN_EP) == 0U);
            CHECK(std::ranges::count(f.log, "fill") == 0);

            f.select(1);
            CHECK(f.mac.complete(IN_EP));
            CHECK(f.host_write({1}));
            CHECK(f.host_write({2}));
            CHECK(f.out.underruns() == 0U);
            CHECK(f.in.underruns() == 0U);
        }
    };

    TEST_CASE("a success reported after the reopening isn't data of the new session")
    {
        fixture f;
        f.select(1);
        f.mac.late_cancellations = true;
        f.select(2);
        for (const auto& p : f.unreported)
        {
            f.mac.report(p.addr, p.xfer);
        }
        f.unreported.clear();
        CHECK(f.out.received.empty());
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
    };

    TEST_CASE("after a configuration change the buffers are reclaimed, the reports are ignored")
    {
        fixture f;
        f.select(1);
        f.mac.late_cancellations = true;
        f.select(1);
        // both buffers of both streams
        f.deconfigure();
        CHECK(f.unreported.size() == 4U);
        f.configure();
        f.select(2);
        CHECK(f.in.in_flight());
        CHECK(f.out.in_flight());
        const auto number = f.armed_number();
        while (not f.unreported.empty())
        {
            f.report_late();
        }
        CHECK(f.mac.pending_count(IN_EP) == 1U);
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.armed_number() == number);
        CHECK(f.mac.complete(IN_EP));
        CHECK(f.armed_number() == number + 1);
        CHECK(f.host_write({1}));
        CHECK(f.host_write({2}));
        CHECK(f.reused == 0U);
    };

    TEST_CASE("foreign and duplicate completions are ignored")
    {
        fixture f;
        f.select(1);
        const auto t = *f.mac.peek(OUT_EP);
        std::array<uint8_t, 8> foreign{};
        f.mac.report(OUT_EP, transfer(t.endpoint(), foreign.data(), 8));
        CHECK(f.out.received.empty());
        CHECK(f.host_write({1}));
        f.mac.report(OUT_EP, t);
        CHECK(f.out.received.size() == 1U);
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
    };
};
