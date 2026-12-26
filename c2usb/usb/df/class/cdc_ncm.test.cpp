// SPDX-License-Identifier: MPL-2.0
#include "usb/df/class/cdc_ncm.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include "c2usb.hpp"
#include "ncm_fixture.hpp"
#include "test_framework.hpp"
#include "usb/class/cdc.hpp"
#include "usb/class/cdc_ncm_ntb.hpp"
#include "usb/df/class/dfu.hpp"
#include "usb/standard/requests.hpp"
#include <system_error>

namespace
{
using namespace usb::df::cdc::ncm;
using c2usb::result;
using test::datagram;
using outcome = usb::df::transfer::outcome;

/// @brief  Records the notifications of the function.
class recorder final : public network_interface
{
  public:
    // NOLINTBEGIN(*-non-private-member-variables-in-classes)
    std::vector<std::pair<state, state>> changes;
    unsigned received{};
    unsigned spaces{};
    unsigned retries{};
    std::function<void()> on_retry;
    // NOLINTEND(*-non-private-member-variables-in-classes)

  private:
    void state_change(function&, state old_state, state new_state) override
    {
        changes.emplace_back(old_state, new_state);
    }
    void data_received(function&) override { ++received; }
    void tx_buffer_available(function&) override { ++spaces; }
    void transfer_retry_needed(function&) override
    {
        ++retries;
        if (on_retry)
        {
            on_retry();
        }
    }
};

constexpr size_t NTB_BYTES = 256;

datagram make_dg(uint8_t value, size_t size = 20)
{
    return datagram(size, value);
}

/// @brief  An NTB with the datagrams, as the peer assembles it.
std::vector<uint8_t> make_ntb(const std::vector<datagram>& dgs)
{
    std::vector<uint32_t> storage(NTB_BYTES / sizeof(uint32_t));
    auto& ntb = usb::cdc::ncm::tx_ntb<16>::create(
        {c2usb::std_layout_cast<uint8_t*>(storage.data()), NTB_BYTES}, {NTB_BYTES, 0}, 0);
    for (const auto& dg : dgs)
    {
        CHECK(ntb.append_datagram(dg.begin(), dg.end()));
    }
    const auto sealed = ntb.seal();
    return {sealed.begin(), sealed.end()};
}

/// @return the size of a datagram that makes an NTB of the given size
size_t dg_size_for(size_t ntb_size)
{
    size_t size = usb::cdc::ncm::DATAGRAM_MIN_LENGTH;
    while ((size < ntb_size) and (make_ntb({make_dg(0, size)}).size() < ntb_size))
    {
        ++size;
    }
    CHECK(make_ntb({make_dg(0, size)}).size() == ntb_size);
    return size;
}

struct fixture : public test::ncm_fixture<recorder, NTB_BYTES>
{
    [[nodiscard]] size_t pending_in() const { return mac.pending_count(IN_EP); }
    [[nodiscard]] size_t pending_out() const { return mac.pending_count(OUT_EP); }

    /// @return the size of the pending IN transfer, or -1
    [[nodiscard]] int pending_in_size() const
    {
        const auto xfer = mac.peek(IN_EP);
        return xfer.has_value() ? xfer->size() : -1;
    }

    result send(const datagram& dg) { return func.send_datagram(dg); }
    result send_held(const datagram& dg)
    {
        std::span<uint8_t> space;
        const auto res = func.allocate_datagram(dg.size(), space);
        if (res != result::ok)
        {
            return res;
        }
        std::ranges::copy(dg, space.begin());
        return func.commit_datagram(space, true);
    }

    /// @brief  The host takes the pending IN transfer.
    /// @return its datagrams, none for a ZLP, or nullopt when nothing is pending, or it's invalid
    std::optional<std::vector<datagram>> host_read(uint16_t* sequence = nullptr)
    {
        const auto xfer = mac.peek(IN_EP);
        if (not xfer.has_value())
        {
            return std::nullopt;
        }
        std::optional<std::vector<datagram>> dgs{std::in_place};
        if (xfer->size() > 0)
        {
            dgs = test::decode_ntb({xfer->data(), xfer->size()});
            if (sequence != nullptr)
            {
                *sequence =
                    c2usb::std_layout_cast<const usb::cdc::ncm::ntb::header<16>*>(xfer->data())
                        ->Sequence;
            }
        }
        mac.complete(IN_EP);
        return dgs;
    }
    /// @brief  The host sends the bytes in one OUT transfer.
    bool host_write(const std::vector<uint8_t>& data, outcome result = outcome::SUCCESS)
    {
        auto xfer = mac.peek(OUT_EP);
        if (not xfer.has_value() or (data.size() > xfer->size()))
        {
            return false;
        }
        std::ranges::copy(data, xfer->data());
        return mac.complete(OUT_EP, static_cast<uint16_t>(data.size()), result);
    }
    datagram peek()
    {
        const auto dg = func.peek_datagram();
        return {dg.begin(), dg.end()};
    }
    /// @brief  Takes a datagram.
    datagram take()
    {
        auto dg = peek();
        func.consume_datagram();
        return dg;
    }
    bool set_input_size(uint32_t size)
    {
        return mac
            .control({usb::cdc::control::SET_NTB_INPUT_SIZE, 0, 0, sizeof(size)},
                     {static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8),
                      static_cast<uint8_t>(size >> 16), static_cast<uint8_t>(size >> 24)})
            .has_value();
    }
    bool set_halt(address addr, bool halt)
    {
        namespace ep = usb::standard::endpoint;
        const auto index = static_cast<uint8_t>(addr);
        return mac.control({halt ? ep::SET_FEATURE : ep::CLEAR_FEATURE, 0, index}).has_value();
    }
    void suspend() { mac.set_power(usb::power::state::L2_SUSPEND); }
    void resume() { mac.set_power(usb::power::state::L0_ON); }
};

using dgs = std::vector<datagram>;

// the stress test checks each datagram against its number
class quiet_netif final : public network_interface
{
  private:
    void state_change(function&, state, state) override {}
    void data_received(function&) override {}
};

constexpr size_t MIN_SIZE = 16;

size_t size_of(uint32_t number)
{
    return MIN_SIZE + ((number * 7) % 90);
}
uint8_t byte_of(uint32_t number, size_t index)
{
    return index < sizeof(number) ? static_cast<uint8_t>(number >> (8 * index))
                                  : static_cast<uint8_t>((number * 31) + index);
}
bool intact(uint32_t number, const std::span<const uint8_t>& dg)
{
    if (dg.size() != size_of(number))
    {
        return false;
    }
    for (size_t i = 0; i < dg.size(); ++i)
    {
        if (dg[i] != byte_of(number, i))
        {
            return false;
        }
    }
    return true;
}
} // namespace

SUITE(cdc_ncm_send)
{
    TEST_CASE("datagrams coalesce into the NTB that follows the one in flight")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK(f.pending_in() == 1U);
        CHECK((f.send(make_dg(2)) == result::ok));
        CHECK((f.send(make_dg(3)) == result::ok));
        CHECK(f.pending_in() == 1U);
        uint16_t sequence = 0xFFFF;
        CHECK((f.host_read(&sequence) == dgs{make_dg(1)}));
        CHECK(sequence == 0U);
        CHECK((f.host_read(&sequence) == dgs{make_dg(2), make_dg(3)}));
        CHECK(sequence == 1U);
        CHECK(f.pending_in() == 0U);
        CHECK(f.netif.retries == 0U);
    };

    TEST_CASE("P1/P2: a completion leaves the NTB alone that a datagram is written into")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1)) == result::ok));
        // the second NTB already has a datagram, and the producer writes the next one into it
        CHECK((f.send(make_dg(2)) == result::ok));
        std::span<uint8_t> dg;
        CHECK((f.func.allocate_datagram(20, dg) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(1)}));
        CHECK(f.pending_in() == 0U);
        std::ranges::fill(dg, 3);
        CHECK((f.func.commit_datagram(dg) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(2), make_dg(3)}));
    };

    TEST_CASE("P1/P2: a discarded datagram lets the NTB go that waited for it")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK((f.send(make_dg(2)) == result::ok));
        std::span<uint8_t> dg;
        CHECK((f.func.allocate_datagram(20, dg) == result::ok));
        std::ranges::fill(dg, 3);
        CHECK((f.host_read() == dgs{make_dg(1)}));
        CHECK(f.pending_in() == 0U);
        f.func.discard_datagram();
        CHECK((f.host_read() == dgs{make_dg(2)}));
        CHECK(f.pending_in() == 0U);
    };

    TEST_CASE("P8: a full function tells when there's space")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1, 200)) == result::ok));
        CHECK((f.send(make_dg(2, 200)) == result::ok));
        std::span<uint8_t> dg;
        CHECK((f.func.allocate_datagram(200, dg) == std::errc::resource_unavailable_try_again));
        CHECK(dg.empty());
        CHECK(f.netif.spaces == 0U);
        CHECK((f.host_read() == dgs{make_dg(1, 200)}));
        CHECK(f.netif.spaces == 1U);
        CHECK((f.send(make_dg(3, 200)) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(2, 200)}));
        CHECK((f.host_read() == dgs{make_dg(3, 200)}));
    };

    TEST_CASE("result codes of a refused datagram")
    {
        fixture f;
        std::span<uint8_t> dg;
        CHECK((f.func.allocate_datagram(20, dg) == std::errc::not_connected));
        CHECK(f.set_configuration(1));
        CHECK(f.set_alt_setting(1));
        CHECK((f.func.allocate_datagram(20, dg) == std::errc::not_connected));
        CHECK(f.connect());
        CHECK((f.func.allocate_datagram(usb::cdc::ncm::DATAGRAM_MIN_LENGTH - 1, dg) ==
               std::errc::invalid_argument));
        CHECK((f.func.allocate_datagram(NTB_BYTES, dg) == std::errc::not_enough_memory));
        f.suspend();
        CHECK((f.func.allocate_datagram(20, dg) == std::errc::network_down));
        CHECK(f.pending_in() == 0U);
    };

    TEST_CASE("P4: a failed submit asks for a retry once, which sends the NTB")
    {
        fixture f;
        CHECK(f.bring_up());
        f.mac.enqueue_result = std::errc::not_enough_memory;
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK(f.netif.retries == 1U);
        CHECK(f.pending_in() == 0U);
        // still failing: asks again, without a recursion
        f.func.retry_transfers();
        CHECK(f.netif.retries == 2U);
        f.mac.enqueue_result = result::ok;
        f.func.retry_transfers();
        CHECK((f.host_read() == dgs{make_dg(1)}));
        CHECK(f.pending_in() == 0U);
        CHECK(f.netif.retries == 2U);
    };

    TEST_CASE("P4: the next commit, or the resume, also sends what failed")
    {
        for (const bool by_resume : {false, true})
        {
            fixture f;
            CHECK(f.bring_up());
            f.mac.enqueue_result = std::errc::not_enough_memory;
            CHECK((f.send(make_dg(1)) == result::ok));
            f.mac.enqueue_result = result::ok;
            if (by_resume)
            {
                f.suspend();
                f.resume();
            }
            else
            {
                CHECK((f.send(make_dg(2)) == result::ok));
            }
            CHECK((f.host_read() == dgs{make_dg(1)}));
            if (not by_resume)
            {
                CHECK((f.host_read() == dgs{make_dg(2)}));
            }
            CHECK(f.pending_in() == 0U);
        }
    };

    TEST_CASE("P4: a failed submit in the completion context")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK((f.send(make_dg(2)) == result::ok));
        f.mac.enqueue_result = std::errc::io_error;
        CHECK((f.host_read() == dgs{make_dg(1)}));
        CHECK(f.netif.retries == 1U);
        CHECK(f.pending_in() == 0U);
        f.mac.enqueue_result = result::ok;
        f.func.retry_transfers();
        CHECK((f.host_read() == dgs{make_dg(2)}));
    };

    TEST_CASE("an aborted transfer drops its NTB, the retry sends the next one")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK((f.send(make_dg(2)) == result::ok));
        CHECK(f.mac.complete(fixture::IN_EP, 0, outcome::CANCELLED));
        CHECK(f.pending_in() == 0U);
        CHECK(f.netif.retries == 1U);
        f.func.retry_transfers();
        CHECK((f.host_read() == dgs{make_dg(2)}));
        CHECK(f.pending_in() == 0U);
    };

    TEST_CASE("a halt keeps the assembled NTB, that is sent once it's cleared")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK((f.send(make_dg(2)) == result::ok));
        CHECK(f.set_halt(fixture::IN_EP, true));
        CHECK(f.pending_in() == 0U);
        CHECK(f.set_halt(fixture::IN_EP, false));
        CHECK((f.host_read() == dgs{make_dg(2)}));
        CHECK((f.func.get_state() == state::CONNECTED));
    };

    TEST_CASE("data is kept through a suspend")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK((f.send(make_dg(2)) == result::ok));
        std::span<uint8_t> dg;
        CHECK((f.func.allocate_datagram(20, dg) == result::ok));
        std::ranges::fill(dg, 3);
        f.suspend();
        CHECK((f.func.get_state() == state::SUSPENDED));
        CHECK((f.func.commit_datagram(dg) == result::ok));
        f.resume();
        CHECK((f.func.get_state() == state::CONNECTED));
        CHECK((f.host_read() == dgs{make_dg(1)}));
        CHECK((f.host_read() == dgs{make_dg(2), make_dg(3)}));
    };
};

SUITE(cdc_ncm_hold)
{
    TEST_CASE("held datagrams are sent together by a flush")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK(not f.func.holding());
        CHECK((f.send_held(make_dg(1)) == result::ok));
        CHECK((f.send_held(make_dg(2)) == result::ok));
        CHECK(f.func.holding());
        CHECK(f.pending_in() == 0U);
        f.func.flush();
        CHECK(not f.func.holding());
        CHECK((f.host_read() == dgs{make_dg(1), make_dg(2)}));
        f.func.flush();
        CHECK(f.pending_in() == 0U);
    };

    TEST_CASE("a datagram that isn't held takes the held ones along")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send_held(make_dg(1)) == result::ok));
        CHECK((f.send(make_dg(2)) == result::ok));
        CHECK(not f.func.holding());
        CHECK((f.host_read() == dgs{make_dg(1), make_dg(2)}));
    };

    TEST_CASE("a datagram isn't held if another one doesn't fit")
    {
        fixture f;
        CHECK(f.bring_up());
        const auto large = make_dg(1, NTB_BYTES / 2);
        CHECK((f.send_held(large) == result::ok));
        CHECK(not f.func.holding());
        CHECK((f.host_read() == dgs{large}));

        // until the NTB is full
        dgs sent;
        while (f.pending_in() == 0U)
        {
            sent.push_back(make_dg(static_cast<uint8_t>(sent.size()), 40));
            CHECK((f.send_held(sent.back()) == result::ok));
        }
        CHECK(sent.size() > 1U);
        CHECK(not f.func.holding());
        CHECK((f.host_read() == sent));
        CHECK(f.pending_in() == 0U);
    };

    TEST_CASE("a completion doesn't send the held datagrams, but does after a flush")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK((f.send_held(make_dg(2)) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(1)}));
        CHECK(f.pending_in() == 0U);
        CHECK((f.send(make_dg(3)) == result::ok));
        CHECK((f.send_held(make_dg(4)) == result::ok));
        f.func.flush();
        CHECK((f.host_read() == dgs{make_dg(2), make_dg(3)}));
        CHECK((f.host_read() == dgs{make_dg(4)}));
    };

    TEST_CASE("a flush during a write leaves the send to its end")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send_held(make_dg(1)) == result::ok));
        std::span<uint8_t> dg;
        CHECK((f.func.allocate_datagram(20, dg) == result::ok));
        f.func.flush();
        CHECK(f.pending_in() == 0U);
        f.func.discard_datagram();
        CHECK((f.host_read() == dgs{make_dg(1)}));
    };

    TEST_CASE("a disconnection drops the held datagrams")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send_held(make_dg(1)) == result::ok));
        CHECK(f.disconnect());
        CHECK(not f.func.holding());
        CHECK(f.connect());
        f.func.flush();
        CHECK(f.pending_in() == 0U);
        CHECK((f.send(make_dg(2)) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(2)}));
    };
};

SUITE(cdc_ncm_input_size)
{
    TEST_CASE("P5: a full packet NTB is ended by a ZLP, unless it reaches the size limit")
    {
        const size_t size = dg_size_for(128);
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1, size)) == result::ok));
        CHECK(f.pending_in_size() == 128);
        CHECK((f.host_read() == dgs{make_dg(1, size)}));
        CHECK(f.pending_in() == 1U);
        CHECK(f.pending_in_size() == 0);
        CHECK(f.host_read().has_value());
        CHECK(f.pending_in() == 0U);

        CHECK(f.set_input_size(128));
        CHECK((f.send(make_dg(2, size)) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(2, size)}));
        CHECK(f.pending_in() == 0U);
    };

    TEST_CASE("P5: the ZLP goes before the next NTB, which would be read as a part of the first")
    {
        const size_t size = dg_size_for(128);
        fixture f;
        CHECK(f.bring_up());
        // the next one is still assembled
        CHECK((f.send(make_dg(1, size)) == result::ok));
        CHECK((f.send(make_dg(2)) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(1, size)}));
        CHECK(f.pending_in_size() == 0);
        CHECK(f.host_read().has_value());
        CHECK((f.host_read() == dgs{make_dg(2)}));

        // the next one is full
        const auto large = make_dg(4, NTB_BYTES - 40);
        CHECK((f.send(make_dg(3, size)) == result::ok));
        CHECK((f.send(large) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(3, size)}));
        CHECK(f.pending_in_size() == 0);
        CHECK(f.host_read().has_value());
        CHECK((f.host_read() == dgs{large}));
        CHECK(f.pending_in() == 0U);
    };

    TEST_CASE("P5: a smaller size applies from the next NTB on")
    {
        const size_t size = dg_size_for(128);
        fixture f;
        CHECK(f.bring_up());
        // in flight, and assembling
        CHECK((f.send(make_dg(1, size)) == result::ok));
        CHECK((f.send(make_dg(2, 40)) == result::ok));
        CHECK((f.send(make_dg(3, 40)) == result::ok));
        CHECK(f.set_input_size(128));
        // still fits in the NTB that was started with the larger size
        CHECK((f.send(make_dg(4, 40)) == result::ok));
        // the limit at the completion is reached: no ZLP
        CHECK((f.host_read() == dgs{make_dg(1, size)}));
        CHECK(f.pending_in_size() > 128);
        // the next one has the new size
        CHECK((f.send(make_dg(5, 40)) == result::ok));
        CHECK((f.send(make_dg(6, 40)) == result::ok));
        std::span<uint8_t> dg;
        CHECK((f.func.allocate_datagram(40, dg) == std::errc::resource_unavailable_try_again));
        CHECK((f.host_read() == dgs{make_dg(2, 40), make_dg(3, 40), make_dg(4, 40)}));
        CHECK(f.pending_in_size() <= 128);
        CHECK((f.host_read() == dgs{make_dg(5, 40), make_dg(6, 40)}));
        // doesn't fit in the host's size
        CHECK((f.func.allocate_datagram(size + 4, dg) == std::errc::not_enough_memory));
        CHECK(f.pending_in() == 0U);
    };

    TEST_CASE("P5: a larger size applies to a sealed NTB's ZLP, and to a started but empty NTB")
    {
        const size_t size = dg_size_for(128);
        fixture f;
        CHECK(f.bring_up());
        CHECK(f.set_input_size(128));
        CHECK((f.send(make_dg(1, 20)) == result::ok));
        CHECK((f.send(make_dg(2, size)) == result::ok));
        std::span<uint8_t> dg;
        // seals the second one
        CHECK((f.func.allocate_datagram(size, dg) == std::errc::resource_unavailable_try_again));
        CHECK(f.set_input_size(256));
        CHECK((f.host_read() == dgs{make_dg(1, 20)}));
        CHECK((f.host_read() == dgs{make_dg(2, size)}));
        // shorter than what the host expects now
        CHECK(f.pending_in_size() == 0);
        CHECK(f.host_read().has_value());

        CHECK(f.set_input_size(128));
        CHECK((f.func.allocate_datagram(20, dg) == result::ok));
        f.func.discard_datagram();
        CHECK(f.set_input_size(256));
        CHECK((f.send(make_dg(3, 200)) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(3, 200)}));
    };

    TEST_CASE("the size is reported, validated, and restored by the configuration")
    {
        fixture f;
        CHECK(f.bring_up());
        const auto get_size = [&f]()
        {
            const auto reply = f.mac.control({usb::cdc::control::GET_NTB_INPUT_SIZE, 0, 0, 4});
            return (reply.has_value() and (reply->size() >= 2)) ? ((*reply)[0] | ((*reply)[1] << 8))
                                                                : -1;
        };
        CHECK(get_size() == 256);
        CHECK(f.set_input_size(128));
        CHECK(get_size() == 128);
        CHECK(not f.set_input_size(257));
        CHECK(not f.set_input_size(0x10080));
        CHECK(not f.set_input_size(0));
        CHECK(get_size() == 128);
        CHECK(f.set_configuration(0));
        CHECK(f.set_configuration(1));
        CHECK(get_size() == 256);
    };
};

SUITE(cdc_ncm_receive)
{
    TEST_CASE("P9: reception starts with the connection")
    {
        fixture f;
        CHECK(f.set_configuration(1));
        CHECK(f.set_alt_setting(1));
        CHECK(f.pending_out() == 0U);
        CHECK((f.func.connect() == result::ok));
        CHECK(f.pending_out() == 0U);
        CHECK(f.complete_notification());
        CHECK(f.pending_out() == 1U);
        // not twice
        CHECK((f.func.connect() == std::errc::connection_already_in_progress));
        CHECK(f.pending_out() == 1U);
    };

    TEST_CASE("P11: a peek repeats the datagram until it's consumed")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK(f.peek().empty());
        CHECK(f.host_write(make_ntb({make_dg(1), make_dg(2)})));
        CHECK(f.netif.received == 1U);
        const auto* data = f.func.peek_datagram().data();
        CHECK(f.func.peek_datagram().data() == data);
        CHECK(f.take() == make_dg(1));
        // consuming twice is the same as once
        f.func.consume_datagram();
        CHECK(f.peek() == make_dg(2));
        CHECK(f.peek() == make_dg(2));
        f.func.consume_datagram();
        CHECK(f.peek().empty());
        // nothing to consume
        f.func.consume_datagram();
        CHECK(f.host_write(make_ntb({make_dg(3)})));
        CHECK(f.take() == make_dg(3));
        CHECK(f.peek().empty());
    };

    TEST_CASE("P10/P11: concatenated NTBs, and NTBs in both slots, are delivered in order")
    {
        fixture f;
        CHECK(f.bring_up());
        auto both = make_ntb({make_dg(1), make_dg(2)});
        const auto second = make_ntb({make_dg(3)});
        both.insert(both.end(), second.begin(), second.end());
        CHECK(f.host_write(both));
        CHECK(f.host_write(make_ntb({make_dg(4)})));
        // both slots are full
        CHECK(f.pending_out() == 0U);
        for (uint8_t i = 1; i <= 3; ++i)
        {
            CHECK(f.take() == make_dg(i));
            CHECK(f.pending_out() == 0U);
        }
        // the first slot is released by the peek past its end
        CHECK(f.peek() == make_dg(4));
        CHECK(f.pending_out() == 1U);
        CHECK(f.host_write(make_ntb({make_dg(5)})));
        CHECK(f.take() == make_dg(4));
        CHECK(f.take() == make_dg(5));
        CHECK(f.peek().empty());
        CHECK(f.pending_out() == 1U);
    };

    TEST_CASE("P11: invalid NTBs are skipped, their slot is received into again")
    {
        fixture f;
        CHECK(f.bring_up());
        auto bad = make_ntb({make_dg(1)});
        bad[0] ^= 0xFF;
        for (unsigned i = 0; i < 3; ++i)
        {
            CHECK(f.host_write(bad));
            CHECK(f.peek().empty());
            CHECK(f.pending_out() == 1U);
        }
        // a short packet, less than a header
        CHECK(f.host_write({1, 2, 3}));
        CHECK(f.host_write(make_ntb({make_dg(2)})));
        CHECK(f.take() == make_dg(2));
        CHECK(f.peek().empty());
        // a good NTB, with a bad one concatenated
        auto half = make_ntb({make_dg(3)});
        half.insert(half.end(), bad.begin(), bad.end());
        CHECK(f.host_write(half));
        CHECK(f.host_write(make_ntb({make_dg(4)})));
        CHECK(f.take() == make_dg(3));
        CHECK(f.take() == make_dg(4));
        CHECK(f.peek().empty());
    };

    TEST_CASE("P10: a reception that fails to start is retried")
    {
        fixture f;
        CHECK(f.set_configuration(1));
        CHECK(f.set_alt_setting(1));
        CHECK((f.func.connect() == result::ok));
        f.mac.enqueue_result = std::errc::not_enough_memory;
        CHECK(f.complete_notification());
        CHECK((f.func.get_state() == state::CONNECTED));
        CHECK(f.netif.retries == 1U);
        CHECK(f.pending_out() == 0U);
        f.mac.enqueue_result = result::ok;
        f.func.retry_transfers();
        CHECK(f.pending_out() == 1U);

        // in the completion context, recovered by the consumer
        f.mac.enqueue_result = std::errc::io_error;
        CHECK(f.host_write(make_ntb({make_dg(1)})));
        CHECK(f.netif.retries == 2U);
        CHECK(f.pending_out() == 0U);
        f.mac.enqueue_result = result::ok;
        CHECK(f.take() == make_dg(1));
        CHECK(f.peek().empty());
        CHECK(f.pending_out() == 1U);
    };

    TEST_CASE("P10: an aborted reception is retried")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK(f.host_write(make_ntb({make_dg(1)}), outcome::CANCELLED));
        CHECK(f.netif.retries == 1U);
        CHECK(f.pending_out() == 0U);
        CHECK(f.netif.received == 0U);
        f.func.retry_transfers();
        CHECK(f.pending_out() == 1U);
        CHECK(f.host_write(make_ntb({make_dg(2)})));
        CHECK(f.take() == make_dg(2));
    };

    TEST_CASE("a halt keeps the received NTB, reception restarts once it's cleared")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK(f.host_write(make_ntb({make_dg(1)})));
        CHECK(f.set_halt(fixture::OUT_EP, true));
        CHECK(f.pending_out() == 0U);
        CHECK(f.set_halt(fixture::OUT_EP, false));
        CHECK(f.pending_out() == 1U);
        CHECK(f.host_write(make_ntb({make_dg(2)})));
        CHECK(f.take() == make_dg(1));
        CHECK(f.take() == make_dg(2));
    };

    TEST_CASE("P12: a reset revokes the held datagram, whose memory stays until the next peek")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK(f.host_write(make_ntb({make_dg(1), make_dg(2)})));
        CHECK(f.host_write(make_ntb({make_dg(3)})));
        const auto held = f.func.peek_datagram();
        CHECK(f.set_alt_setting(0));
        CHECK(f.set_alt_setting(1));
        CHECK(f.connect());
        // the reception goes to the other slot
        CHECK(f.pending_out() == 1U);
        CHECK(f.host_write(make_ntb({make_dg(4), make_dg(5)})));
        CHECK(f.pending_out() == 0U);
        CHECK(std::ranges::all_of(held, [](uint8_t b) { return b == 1; }));
        // belongs to the revoked datagram, so it doesn't skip a new one
        f.func.consume_datagram();
        CHECK(f.take() == make_dg(4));
        CHECK(f.pending_out() == 1U);
        CHECK(f.take() == make_dg(5));
        CHECK(f.peek().empty());
    };

    TEST_CASE("P12: after a reset the same slot starts over")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK(f.host_write(make_ntb({make_dg(1), make_dg(2)})));
        CHECK(f.take() == make_dg(1));
        CHECK(f.peek() == make_dg(2));
        CHECK(f.set_configuration(0));
        CHECK(f.peek().empty());
        CHECK(f.bring_up());
        for (uint8_t i = 3; i < 6; ++i)
        {
            CHECK(f.host_write(make_ntb({make_dg(i), make_dg(i)})));
            CHECK(f.take() == make_dg(i));
            CHECK(f.take() == make_dg(i));
            CHECK(f.peek().empty());
        }
    };

    TEST_CASE("P12: a consumer races resets, and gets each datagram intact and in order")
    {
        fixture f;
        std::atomic<bool> stop{};
        std::atomic<uint32_t> wrong{};
        std::atomic<uint32_t> taken{};
        std::thread consumer{
            [&]
            {
                unsigned last = 0;
                while (not stop)
                {
                    const auto dg = f.func.peek_datagram();
                    if (dg.empty())
                    {
                        std::this_thread::yield();
                        continue;
                    }
                    // the number and the size of the datagram, filled with the
                    // former's low byte
                    const unsigned number = static_cast<unsigned>(dg[0] | (dg[1] << 8U));
                    const auto rest = dg.subspan(2);
                    if ((number <= last) or
                        not std::ranges::all_of(rest, [&](uint8_t b)
                                                { return b == static_cast<uint8_t>(number); }))
                    {
                        ++wrong;
                    }
                    last = number;
                    ++taken;
                    f.func.consume_datagram();
                }
            }};
        unsigned number = 0;
        const auto next_dg = [&number]()
        {
            ++number;
            auto dg = make_dg(static_cast<uint8_t>(number), 20 + (number % 30));
            dg[1] = static_cast<uint8_t>(number >> 8U);
            return dg;
        };
        // reset by the alternate setting, within the same configuration
        unsigned failed = f.set_configuration(1) ? 0U : 1U;
        for (unsigned round = 0; round < 2000; ++round)
        {
            failed += (f.set_alt_setting(1) and f.connect()) ? 0U : 1U;
            for (unsigned i = 0; i < (round % 7); ++i)
            {
                std::ignore = f.host_write(make_ntb({next_dg(), next_dg()}));
                if ((i % 3) == 0)
                {
                    std::this_thread::yield();
                }
            }
            failed += f.set_alt_setting(0) ? 0U : 1U;
        }
        stop = true;
        consumer.join();
        CHECK(failed == 0U);
        CHECK(wrong.load() == 0U);
        CHECK(taken.load() > 0U);
    };
};

SUITE(cdc_ncm_link)
{
    TEST_CASE("P6: a disconnection drops what isn't sent or received, and cancels both endpoints")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1, 200)) == result::ok));
        CHECK((f.send(make_dg(2)) == result::ok));
        CHECK(f.host_write(make_ntb({make_dg(3)})));
        CHECK((f.func.disconnect() == result::ok));
        // both keep going until the notification is sent
        CHECK(f.pending_in() == 1U);
        CHECK(f.pending_out() == 1U);
        CHECK(f.complete_notification());
        CHECK((f.func.get_state() == state::ENABLED));
        CHECK(f.pending_in() == 0U);
        CHECK(f.pending_out() == 0U);
        CHECK(f.peek().empty());
        CHECK((f.send(make_dg(4)) == std::errc::not_connected));
        // not a failure to retry
        CHECK(f.netif.retries == 0U);
        f.func.retry_transfers();
        CHECK(f.pending_in() == 0U);
        CHECK(f.pending_out() == 0U);

        CHECK(f.connect());
        CHECK(f.pending_in() == 0U);
        CHECK(f.pending_out() == 1U);
        CHECK((f.send(make_dg(5)) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(5)}));
        CHECK(f.host_write(make_ntb({make_dg(6)})));
        CHECK(f.take() == make_dg(6));
    };

    TEST_CASE("P6: a sealed NTB is dropped too")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1, 200)) == result::ok));
        CHECK((f.send(make_dg(2, 200)) == result::ok));
        CHECK((f.send(make_dg(3, 200)) == std::errc::resource_unavailable_try_again));
        CHECK(f.disconnect());
        CHECK(f.connect());
        CHECK(f.pending_in() == 0U);
        CHECK((f.send(make_dg(4)) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(4)}));
        CHECK(f.pending_in() == 0U);
    };

    TEST_CASE("P7: a commit that a reset overtook drops the datagram")
    {
        using action = std::function<void(fixture&)>;
        const std::vector<action> resets{
            [](fixture& f) { CHECK(f.set_alt_setting(0)); },
            [](fixture& f) { CHECK(f.set_configuration(0)); },
            [](fixture& f) { CHECK(f.disconnect()); },
            [](fixture& f)
            {
                CHECK(f.disconnect());
                CHECK(f.connect());
            },
            [](fixture& f)
            {
                CHECK(f.set_alt_setting(1));
                CHECK(f.connect());
            },
            [](fixture& f)
            {
                CHECK(f.set_configuration(0));
                CHECK(f.bring_up());
            },
        };
        for (const auto& reset : resets)
        {
            fixture f;
            CHECK(f.bring_up());
            CHECK((f.send(make_dg(1)) == result::ok));
            CHECK((f.send(make_dg(2)) == result::ok));
            std::span<uint8_t> dg;
            CHECK((f.func.allocate_datagram(20, dg) == result::ok));
            reset(f);
            std::ranges::fill(dg, 3);
            CHECK((f.func.commit_datagram(dg) == std::errc::connection_reset));
            CHECK(f.pending_in() == 0U);
            if (f.func.get_state() != state::CONNECTED)
            {
                CHECK(f.bring_up());
            }
            CHECK((f.send(make_dg(4)) == result::ok));
            CHECK((f.host_read() == dgs{make_dg(4)}));
            CHECK(f.pending_in() == 0U);
        }
    };

    TEST_CASE("P7: the alternate setting starts the sequence numbers over")
    {
        fixture f;
        CHECK(f.bring_up());
        uint16_t sequence = 0xFFFF;
        for (uint8_t i = 0; i < 3; ++i)
        {
            CHECK((f.send(make_dg(i)) == result::ok));
            CHECK((f.host_read(&sequence) == dgs{make_dg(i)}));
            CHECK(sequence == i);
        }
        CHECK(f.set_alt_setting(1));
        CHECK(f.connect());
        CHECK((f.send(make_dg(9)) == result::ok));
        CHECK((f.host_read(&sequence) == dgs{make_dg(9)}));
        CHECK(sequence == 0U);
    };

    TEST_CASE("the state changes, and their order")
    {
        using change = std::pair<state, state>;
        fixture f;
        CHECK(f.bring_up());
        f.suspend();
        f.resume();
        CHECK(f.disconnect());
        CHECK(f.set_alt_setting(0));
        CHECK(f.set_alt_setting(0));
        CHECK(((f.netif.changes == std::vector<change>{{state::DISABLED, state::ENABLED},
                                                       {state::ENABLED, state::CONNECTED},
                                                       {state::CONNECTED, state::SUSPENDED},
                                                       {state::SUSPENDED, state::CONNECTED},
                                                       {state::CONNECTED, state::ENABLED},
                                                       {state::ENABLED, state::DISABLED}})));
    };

    TEST_CASE("a notification that completes during suspend takes effect on resume")
    {
        fixture f;
        CHECK(f.set_configuration(1));
        CHECK(f.set_alt_setting(1));
        CHECK((f.func.connect() == result::ok));
        f.suspend();
        CHECK((f.func.connect() == std::errc::network_down));
        CHECK(f.complete_notification());
        CHECK((f.func.get_state() == state::SUSPENDED));
        f.resume();
        CHECK((f.func.get_state() == state::CONNECTED));
        CHECK(f.pending_out() == 1U);

        CHECK((f.func.disconnect() == result::ok));
        f.suspend();
        CHECK(f.complete_notification());
        f.resume();
        CHECK((f.func.get_state() == state::ENABLED));
        CHECK(f.pending_out() == 0U);
    };

    TEST_CASE("a failed notification keeps the state, and can be repeated")
    {
        fixture f;
        CHECK(f.set_configuration(1));
        CHECK(f.set_alt_setting(1));
        CHECK((f.func.connect() == result::ok));
        CHECK((f.func.connect() == std::errc::device_or_resource_busy));
        f.netif.changes.clear();
        CHECK(f.complete_notification(outcome::CANCELLED));
        CHECK(((f.netif.changes ==
                std::vector<std::pair<state, state>>{{state::ENABLED, state::ENABLED}})));
        CHECK(f.pending_out() == 0U);
        f.mac.enqueue_result = std::errc::not_enough_memory;
        CHECK((f.func.connect() == std::errc::not_enough_memory));
        f.mac.enqueue_result = result::ok;
        CHECK(f.connect());

        CHECK((f.func.disconnect() == result::ok));
        CHECK((f.func.disconnect() == std::errc::device_or_resource_busy));
        CHECK(f.complete_notification(outcome::CANCELLED));
        CHECK((f.func.get_state() == state::CONNECTED));
        CHECK(f.pending_out() == 1U);
        CHECK(f.disconnect());
    };

    TEST_CASE("the notifications are sent from the application's buffer")
    {
        using namespace usb::df::cdc::ncm;
        // without initialization, as in Zephyr's __nocache
        ntb_buffer<NTB_BYTES> buffers{};
        buffers.notification->fill(std::byte{0xA5});
        const void* const start = buffers.notification->data();

        fixture f;
        recorder netif;
        function func{fixture::HOST_ADDRESS, netif, buffers};
        // another function comes first, so the interface numbers are 1 and 2
        usb::df::dfu::runtime_function dfu{"dfu", [] {}};
        const auto cfg = usb::df::config::make_config(
            usb::df::config::header(usb::df::config::power::bus(100)), dfu.config_entry(),
            func.config_entry(usb::speed::FULL, fixture::OUT_EP, fixture::IN_EP, fixture::NOTIFY_EP,
                              1));
        f.device.set_config(cfg);
        CHECK(f.set_configuration(1));
        // the notifications take the interface number from the host's requests
        CHECK(f.mac.control({usb::cdc::control::GET_NTB_PARAMETERS, 0, 1, 28}).has_value());
        CHECK(f.mac.control({usb::standard::interface::SET_INTERFACE, 1, 2}).has_value());

        const auto sent = [&]() -> std::vector<uint8_t>
        {
            const auto xfer = f.mac.peek(fixture::NOTIFY_EP);
            if (not xfer.has_value() or (xfer->data() != start))
            {
                return {};
            }
            return {xfer->data(), xfer->data() + xfer->size()};
        };
        // TODO: wLength of the speed change should be 8, usb::cdc::notification::header drops it
        const std::vector<uint8_t> connected{0xA1, 0x2A, 0, 0,    1,    0,    0, 0, 0x40,
                                             0x42, 0x0F, 0, 0x40, 0x42, 0x0F, 0, // 1000000 bps
                                             0xA1, 0x00, 1, 0,    1,    0,    0, 0};
        const std::vector<uint8_t> disconnected{0xA1, 0x00, 0, 0, 1, 0, 0, 0};
        // the second round follows a disconnection, which reuses the memory
        for (int round = 0; round < 2; ++round)
        {
            CHECK((func.connect(1000000) == result::ok));
            CHECK(sent() == connected);
            CHECK(f.complete_notification());
            CHECK((func.get_state() == state::CONNECTED));
            CHECK((func.disconnect() == result::ok));
            CHECK(sent() == disconnected);
            CHECK(f.complete_notification());
            CHECK((func.get_state() == state::ENABLED));
        }
        CHECK(f.set_configuration(0));
    };

    TEST_CASE("an interrupted notification leaves the next activation alone")
    {
        fixture f;
        CHECK(f.set_configuration(1));
        CHECK(f.set_alt_setting(1));
        CHECK((f.func.connect() == result::ok));
        CHECK(f.set_alt_setting(0));
        CHECK((f.func.get_state() == state::DISABLED));
        CHECK(f.set_alt_setting(1));
        CHECK(f.connect());
        CHECK(f.pending_out() == 1U);
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK((f.host_read() == dgs{make_dg(1)}));
    };

    TEST_CASE("more NTB buffers queue more received NTBs, which are taken in order")
    {
        test::ncm_fixture<quiet_netif, NTB_BYTES, 4> f;
        CHECK(f.bring_up());
        const auto host_write = [&](const std::vector<uint8_t>& ntb)
        {
            auto xfer = f.mac.peek(fixture::OUT_EP);
            if (not xfer.has_value())
            {
                return false;
            }
            std::ranges::copy(ntb, xfer->data());
            return f.mac.complete(fixture::OUT_EP, static_cast<uint16_t>(ntb.size()));
        };
        // the second round wraps around the ring
        for (uint32_t round = 0; round < 2; ++round)
        {
            for (uint32_t i = 0; i < 4; ++i)
            {
                CHECK(host_write(make_ntb({make_dg(i)})));
            }
            CHECK(not host_write(make_ntb({make_dg(4)})));
            for (uint32_t i = 0; i < 4; ++i)
            {
                const auto dg = f.func.peek_datagram();
                CHECK((datagram{dg.begin(), dg.end()} == make_dg(i)));
                f.func.consume_datagram();
            }
            CHECK(f.func.peek_datagram().empty());
        }
    };

    TEST_CASE("cleanup() scrubs the buffers")
    {
        fixture f;
        CHECK(f.bring_up());
        CHECK((f.send(make_dg(1)) == result::ok));
        CHECK(f.host_write(make_ntb({make_dg(2)})));
        CHECK(f.set_configuration(0));
        CHECK(&f.func.cleanup() == &f.netif);
        CHECK(std::ranges::all_of(*f.buffers.in, [](uint32_t w) { return w == 0; }));
        CHECK(std::ranges::all_of(*f.buffers.out, [](uint32_t w) { return w == 0; }));
    };
};

/// @param  hold: whether datagrams are held, and flushed by the host's thread
void send_during_completions(bool hold)
{
    constexpr uint32_t TOTAL = 200000;
    constexpr auto STALL_TIMEOUT = std::chrono::seconds(5);
    using clock = std::chrono::steady_clock;
    using stress_fixture = test::ncm_fixture<quiet_netif>;
    stress_fixture f;
    CHECK(f.bring_up());

    std::atomic<bool> stop{};
    std::atomic<bool> stalled{};
    std::atomic<uint32_t> invalid_ntbs{};
    std::atomic<uint32_t> wrong_datagrams{};
    std::atomic<uint32_t> received{};

    std::thread host{[&]
                     {
                         auto progress = clock::now();
                         while ((received < TOTAL) and not stop)
                         {
                             const auto xfer = f.mac.peek(stress_fixture::IN_EP);
                             if (not xfer.has_value())
                             {
                                 if (hold)
                                 {
                                     f.func.flush();
                                 }
                                 if ((clock::now() - progress) > STALL_TIMEOUT)
                                 {
                                     stalled = true;
                                     stop = true;
                                 }
                                 std::this_thread::yield();
                                 continue;
                             }
                             progress = clock::now();
                             if (xfer->size() > 0)
                             {
                                 const auto dgs = test::decode_ntb({xfer->data(), xfer->size()});
                                 if (not dgs.has_value())
                                 {
                                     ++invalid_ntbs;
                                     stop = true;
                                     return;
                                 }
                                 for (const auto& dg : *dgs)
                                 {
                                     if (not intact(received, dg))
                                     {
                                         ++wrong_datagrams;
                                         stop = true;
                                         return;
                                     }
                                     ++received;
                                 }
                             }
                             f.mac.complete(stress_fixture::IN_EP);
                         }
                     }};

    uint32_t sent = 0;
    uint32_t failed_commits = 0;
    uint32_t attempts = 0;
    while ((sent < TOTAL) and not stop)
    {
        std::span<uint8_t> dg;
        if (f.func.allocate_datagram(size_of(sent), dg) != c2usb::result::ok)
        {
            std::this_thread::yield();
            continue;
        }
        for (size_t i = 0; i < dg.size(); ++i)
        {
            dg[i] = byte_of(sent, i);
            if ((i == MIN_SIZE) and ((++attempts % 16) == 0))
            {
                // widens the window between the allocation and the commit
                std::this_thread::yield();
            }
        }
        if (f.func.commit_datagram(dg, hold and ((sent % 8) != 0)) != c2usb::result::ok)
        {
            ++failed_commits;
        }
        ++sent;
    }
    host.join();
    CHECK(not stalled.load());
    CHECK(invalid_ntbs.load() == 0U);
    CHECK(wrong_datagrams.load() == 0U);
    CHECK(failed_commits == 0U);
    CHECK(received.load() == TOTAL);
}

SUITE(cdc_ncm_stress)
{
    TEST_CASE("datagrams committed while NTBs complete arrive once, in order and intact")
    {
        send_during_completions(false);
    };

    TEST_CASE("held datagrams, flushed meanwhile, arrive once, in order and intact")
    {
        send_during_completions(true);
    };
};
