// SPDX-License-Identifier: MPL-2.0
#include "usb/df/stream/bulk.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <vector>
#include "acm_fixture.hpp"
#include "death_test.hpp"
#include "fake_mac.hpp"
#include "test_framework.hpp"
#include "usb/df/config.hpp"
#include "usb/df/config_factory.hpp"
#include "usb/df/function.hpp"
#include "usb/df/stream/bulk_in.hpp"
#include "usb/df/stream/bulk_out.hpp"
#include "usb/df/stream/byte_in.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
#include "usb/standard/descriptors.hpp"

namespace
{
using usb::df::ep_handle;
using usb::df::transfer;
using usb::df::stream::bulk;
using ep_desc = usb::standard::descriptor::endpoint;
using usb::result;
using usb::endpoint::address;
using slot_index = bulk::slot_index;
using outcome = transfer::outcome;

constexpr address OUT_EP{0x01};
constexpr address IN_EP{0x81};
constexpr uint16_t MPS = 8;
constexpr size_t SLOT = 8;

/// @brief  The interleaving probe: called at each step of the streams' operations that the tests
///         can reach (formatter, hooks, port), to inject a completion or a stop right there.
std::function<void(const char*)>& probe()
{
    static std::function<void(const char*)> fn;
    return fn;
}
void probe_at(const char* point)
{
    if (probe())
    {
        probe()(point);
    }
}

/// @brief  The state of a stream, for white-box checks.
template <class Base>
class inspected : public Base
{
  public:
    using Base::Base;
    [[nodiscard]] unsigned slot_state(slot_index i) const { return this->load().slot(i); }
    [[nodiscard]] bool has_data() const { return this->load().has(Base::DIRTY); }
    [[nodiscard]] bool zlp_pending() const { return this->load().has(Base::ZLP); }

    unsigned retries_needed{};                // NOLINT(*-non-private-member-*)
    std::function<void()> on_retry_needed_fn; // NOLINT(*-non-private-member-*)

  private:
    void on_retry_needed() override
    {
        ++retries_needed;
        if (on_retry_needed_fn)
        {
            on_retry_needed_fn();
        }
    }
};

/// @brief  A byte stream, that counts its notifications.
class byte_in final : public inspected<usb::df::stream::byte_in>
{
  public:
    using base = inspected<usb::df::stream::byte_in>;
    explicit byte_in(const std::span<uint8_t>& buffer, slot_index slots = 2)
        : base(buffer, slots)
    {}
    unsigned spaces{};                                // NOLINT(*-non-private-member-*)
    size_t limit{std::numeric_limits<size_t>::max()}; // NOLINT(*-non-private-member-*)
    std::function<void()> on_space_fn;                // NOLINT(*-non-private-member-*)

  private:
    void on_space() override
    {
        probe_at("on_space");
        ++spaces;
        if (on_space_fn)
        {
            on_space_fn();
        }
    }
    [[nodiscard]] size_t zlp_limit() const override { return limit; }
};

/// @brief  A formatter shaped like NCM's: each slot is a block with a 2-byte header (the slot
///         index and a seal marker), datagrams allocated whole or not at all, and a 2-byte trailer
///         with the datagram count, written when the block is sealed.
class block_in final : public inspected<usb::df::stream::bulk_in>
{
  public:
    using base = inspected<usb::df::stream::bulk_in>;
    static constexpr size_t HEADER = 2;
    static constexpr size_t TRAILER = 2;

    explicit block_in(const std::span<uint8_t>& buffer, slot_index slots = 2)
        : base(buffer, slots)
    {}
    std::array<unsigned, MAX_SLOTS> seals{};          // NOLINT(*-non-private-member-*)
    size_t limit{std::numeric_limits<size_t>::max()}; // NOLINT(*-non-private-member-*)
    unsigned spaces{};                                // NOLINT(*-non-private-member-*)

  private:
    void format_init(slot_index slot, const std::span<uint8_t>& space) override
    {
        probe_at("init");
        space[0] = slot;
        space[1] = 0;
        pos_[slot] = HEADER;
        count_[slot] = 0;
    }
    std::span<uint8_t> format_allocate(slot_index slot, const std::span<uint8_t>& space,
                                       size_t size) override
    {
        probe_at("allocate");
        if ((pos_[slot] + size + TRAILER) > space.size())
        {
            return {};
        }
        return space.subspan(pos_[slot], size);
    }
    void format_commit(slot_index slot, [[maybe_unused]] const std::span<uint8_t>& space,
                       const std::span<uint8_t>& written) override
    {
        assert(written.data() == (space.data() + pos_[slot]));
        pos_[slot] += written.size();
        count_[slot]++;
        probe_at("commit");
    }
    size_type format_seal(slot_index slot, const std::span<uint8_t>& space) override
    {
        probe_at("seal");
        seals[slot]++;
        space[1] = static_cast<uint8_t>(space[1] + 1);
        space[pos_[slot]] = 0xEE;
        space[pos_[slot] + 1] = count_[slot];
        return static_cast<size_type>(pos_[slot] + TRAILER);
    }
    void on_space() override
    {
        probe_at("on_space");
        ++spaces;
    }
    [[nodiscard]] size_t zlp_limit() const override { return limit; }

    std::array<size_t, MAX_SLOTS> pos_{};
    std::array<uint8_t, MAX_SLOTS> count_{};
};

/// @brief  An OUT stream with an optional completion hook, that counts its notifications.
class byte_out final : public inspected<usb::df::stream::bulk_out>
{
  public:
    using base = inspected<usb::df::stream::bulk_out>;
    explicit byte_out(const std::span<uint8_t>& buffer, slot_index slots = 2)
        : base(buffer, slots)
    {}
    unsigned data_count{};                                                // NOLINT(*-non-*)
    std::function<size_type(slot_index, const std::span<uint8_t>&)> hook; // NOLINT(*-non-*)

  private:
    size_type on_received(slot_index slot, const std::span<uint8_t>& data) override
    {
        probe_at("received");
        return hook ? hook(slot, data) : static_cast<size_type>(data.size());
    }
    void on_data() override
    {
        probe_at("on_data");
        ++data_count;
    }
};

/// @brief  A function with a streamed OUT and a streamed IN endpoint, which it starts once
///         they're open, and stops before closing them.
class stream_function final : public usb::df::function
{
  public:
    stream_function(usb::df::stream::bulk_in& in, usb::df::stream::bulk_out& out)
        : usb::df::function(0), in_(in), out_(out)
    {}

    void describe_config(const usb::df::config::interface&, uint8_t,
                         usb::df::buffer&) const override
    {}
    void reopen(const usb::df::config::interface& iface)
    {
        disable(iface);
        enable(iface, 0);
    }
    void close(const usb::df::config::interface& iface) { disable(iface); }
    void open(const usb::df::config::interface& iface) { enable(iface, 0); }
    bool autostart{true}; // NOLINT(*-non-private-member-variables-in-classes)

  private:
    void enable(const usb::df::config::interface& iface, uint8_t) override
    {
        open_streams(iface.endpoints(), ephs_);
        if (autostart)
        {
            out_.start();
            in_.start();
        }
    }
    void disable(const usb::df::config::interface&) override
    {
        in_.stop();
        out_.stop();
        close_streams(ephs_);
    }

    usb::df::stream::bulk_in& in_;
    usb::df::stream::bulk_out& out_;
    std::array<ep_handle, 2> ephs_{};
};

template <class In = byte_in, size_t IN_SLOTS = 2, size_t OUT_SLOTS = 2>
struct fixture
{
    alignas(std::uintptr_t) std::array<uint8_t, IN_SLOTS * SLOT> in_buf{};
    alignas(std::uintptr_t) std::array<uint8_t, OUT_SLOTS * SLOT> out_buf{};
    test::fake_mac mac;
    In in{in_buf, IN_SLOTS};
    byte_out out{out_buf, OUT_SLOTS};
    stream_function func{in, out};
    usb::df::config::elements<5> cfg;
    std::vector<std::vector<uint8_t>> sent;

    fixture()
        : cfg(usb::df::config::make_config(
              usb::df::config::header(usb::df::config::power::bus(100)),
              usb::df::config::to_elements(
                  {usb::df::config::interface(func),
                   usb::df::config::endpoint(ep_desc::bulk(OUT_EP, MPS), out),
                   usb::df::config::endpoint(ep_desc::bulk(IN_EP, MPS), in)})))
    {
        probe() = {};
    }
    ~fixture() { probe() = {}; }
    fixture(const fixture&) = delete;
    fixture& operator=(const fixture&) = delete;
    fixture(fixture&&) = delete;
    fixture& operator=(fixture&&) = delete;

    [[nodiscard]] const usb::df::config::interface& iface() const
    {
        const auto cfg_view = usb::df::config::view(cfg);
        return cfg_view.interfaces()[0];
    }
    void configure()
    {
        const auto cfg_view = usb::df::config::view(cfg);
        mac.set_config(cfg_view);
        func.init(cfg_view.interfaces()[0], &mac);
    }
    void deconfigure()
    {
        func.deinit(iface());
        mac.set_config({});
    }

    /// @brief  The host reads the IN transfer: records its data, and completes it.
    bool host_read(outcome result = outcome::SUCCESS)
    {
        auto t = mac.peek(IN_EP);
        if (not t.has_value())
        {
            return false;
        }
        if (result == outcome::SUCCESS)
        {
            sent.emplace_back(t->data(), t->data() + t->size());
        }
        return mac.complete(IN_EP, std::nullopt, result);
    }
    /// @return the size of the pending IN transfer, or -1
    [[nodiscard]] int pending_in_size() const
    {
        auto t = mac.peek(IN_EP);
        return t.has_value() ? t->size() : -1;
    }
    /// @brief  The host writes into the pending OUT transfer.
    bool host_write(const std::vector<uint8_t>& data, outcome result = outcome::SUCCESS)
    {
        auto t = mac.peek(OUT_EP);
        if (not t.has_value())
        {
            return false;
        }
        std::copy(data.begin(), data.end(), t->data());
        return mac.complete(OUT_EP, static_cast<uint16_t>(data.size()), result);
    }
    [[nodiscard]] const uint8_t* in_slot(size_t i) const { return in_buf.data() + (i * SLOT); }
    [[nodiscard]] const uint8_t* out_slot(size_t i) const { return out_buf.data() + (i * SLOT); }
};

std::vector<uint8_t> seq(uint8_t first, size_t count)
{
    std::vector<uint8_t> v(count);
    for (size_t i = 0; i < count; ++i)
    {
        v[i] = static_cast<uint8_t>(first + i);
    }
    return v;
}

size_t write(usb::df::stream::bulk_in& s, const std::vector<uint8_t>& data)
{
    return s.write(data);
}

std::vector<uint8_t> read(usb::df::stream::bulk_out& s, size_t max = 64)
{
    std::vector<uint8_t> v(max);
    v.resize(s.read(v));
    return v;
}

/// @brief  Writes a datagram of the given size and fill byte through begin/end_write.
result write_datagram(usb::df::stream::bulk_in& s, size_t size, uint8_t fill,
                      const std::function<void()>& between = {})
{
    std::span<uint8_t> space;
    auto res = s.begin_write(size, space);
    if (res != result::ok)
    {
        return res;
    }
    std::fill(space.begin(), space.end(), fill);
    probe_at("write");
    if (between)
    {
        between();
    }
    return s.end_write(space);
}

/// @brief  Decodes the datagram fill bytes of the sent blocks, checking their frames.
bool decode_blocks(const std::vector<std::vector<uint8_t>>& blocks, std::vector<uint8_t>& fills,
                   size_t dg_size)
{
    for (const auto& b : blocks)
    {
        if (b.empty())
        {
            // a ZLP
            continue;
        }
        if (b.size() < (block_in::HEADER + block_in::TRAILER))
        {
            return false;
        }
        if (b[1] != 1)
        {
            // not sealed exactly once
            return false;
        }
        const size_t count = b[b.size() - 1];
        if ((b[b.size() - 2] != 0xEE) or
            (b.size() != (block_in::HEADER + block_in::TRAILER + (count * dg_size))))
        {
            return false;
        }
        for (size_t i = 0; i < count; ++i)
        {
            fills.push_back(b[block_in::HEADER + (i * dg_size)]);
        }
    }
    return true;
}

} // namespace

// The serial_tx_buffer scenarios, against the byte IN stream: the oracle.
SUITE(bulk_in_stream_bytes)
{
    TEST_CASE("first write starts a transfer, next write is queued")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, 3)) == 3U);
        auto t = f.mac.peek(IN_EP);
        CHECK(t.has_value());
        CHECK(t->data() == f.in_slot(0));
        CHECK(t->size() == 3);

        // slot 0 is in flight, this goes to slot 1 without starting a transfer
        CHECK(write(f.in, seq(4, 2)) == 2U);
        CHECK(f.mac.pending_count(IN_EP) == 1U);

        // the completion starts the queued slot
        CHECK(f.host_read());
        t = f.mac.peek(IN_EP);
        CHECK(t.has_value());
        CHECK(t->data() == f.in_slot(1));
        CHECK(t->size() == 2);
        CHECK(t->data()[0] == 4);
        CHECK(f.in.spaces == 1U);

        CHECK(f.host_read());
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(not f.in.in_flight());

        // all free again: a new write starts at once
        CHECK(write(f.in, seq(6, 1)) == 1U);
        CHECK(f.mac.pending_count(IN_EP) == 1U);
        f.deconfigure();
    };

    TEST_CASE("a full slot is followed by a ZLP")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 0);
        CHECK(f.host_read());
        CHECK(f.mac.pending_count(IN_EP) == 0U);

        // both slots free: a write starts, the next one queues behind it
        CHECK(write(f.in, seq(1, 2)) == 2U);
        CHECK(f.pending_in_size() == 2);
        CHECK(write(f.in, seq(3, 2)) == 2U);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 2);
        CHECK(f.mac.peek(IN_EP)->data()[0] == 3);
        f.deconfigure();
    };

    TEST_CASE("data written while a ZLP is pending is sent after it")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 0);
        CHECK(write(f.in, seq(1, 3)) == 3U);
        CHECK(f.mac.pending_count(IN_EP) == 1U);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 3);
        CHECK(f.mac.peek(IN_EP)->data() == f.in_slot(1));
        f.deconfigure();
    };

    TEST_CASE("no ZLP when more data is queued")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        CHECK(write(f.in, seq(9, 1)) == 1U);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 1);
        CHECK(f.host_read());
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        f.deconfigure();
    };

    TEST_CASE("the ZLP limit: no ZLP after a transfer that reaches it")
    {
        fixture f;
        f.in.limit = SLOT;
        f.configure();
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        CHECK(f.host_read());
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        f.in.limit = SLOT + 1;
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 0);
        f.deconfigure();
    };

    TEST_CASE("a failed submit keeps the data, in order, for the next write")
    {
        // serial_tx_buffer's cancel_consume() appended the next write to the same side;
        // the stream keeps the failed slot sealed, and sends the next write after it
        fixture f;
        f.configure();
        f.mac.enqueue_result = result::network_down;
        CHECK(write(f.in, seq(1, 2)) == 2U);
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(f.in.slot_state(0) == 2U); // SEALED
        CHECK(not f.in.in_flight());
        f.mac.enqueue_result = result::ok;
        CHECK(write(f.in, seq(3, 2)) == 2U);
        CHECK(f.pending_in_size() == 2);
        CHECK(f.mac.peek(IN_EP)->data()[0] == 1);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 2);
        CHECK(f.mac.peek(IN_EP)->data()[0] == 3);
        f.deconfigure();
    };

    TEST_CASE("a failed ZLP doesn't resend the data")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        f.mac.enqueue_result = result::network_down;
        CHECK(f.host_read());
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(f.in.zlp_pending());
        f.mac.enqueue_result = result::ok;
        // resuming sends the ZLP
        f.in.resume();
        CHECK(f.pending_in_size() == 0);
        CHECK(f.host_read());
        // data written after the failed ZLP goes first, the ZLP stays pending after it
        f.mac.enqueue_result = result::network_down;
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        CHECK(f.host_read() == false);
        f.in.resume();
        f.mac.enqueue_result = result::ok;
        CHECK(write(f.in, seq(1, 1)) == 1U);
        CHECK(f.pending_in_size() == SLOT);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 1);
        CHECK(f.host_read());
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        f.deconfigure();
    };

    TEST_CASE("full stream accepts no more data")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        CHECK(write(f.in, seq(1, SLOT + 1)) == SLOT);
        CHECK(write(f.in, seq(1, 1)) == 0U);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == SLOT);
        f.deconfigure();
    };

    TEST_CASE("a write restarts the transfer, even when all slots are full")
    {
        fixture f;
        f.configure();
        f.mac.enqueue_result = result::network_down;
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        CHECK(write(f.in, seq(1, 1)) == 0U);
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        f.mac.enqueue_result = result::ok;
        // nothing fits, but the write sends the oldest sealed slot
        CHECK(write(f.in, seq(1, 1)) == 0U);
        CHECK(f.pending_in_size() == SLOT);
        CHECK(f.mac.peek(IN_EP)->data() == f.in_slot(0));
        f.deconfigure();
    };

    TEST_CASE("discard keeps the transfer in flight, and drops the queued data")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, 3)) == 3U);
        CHECK(write(f.in, seq(4, 2)) == 2U);
        f.in.discard();

        // the endpoint still owns slot 0: a write may not start, nor overwrite it
        CHECK(write(f.in, seq(6, 1)) == 1U);
        CHECK(f.mac.pending_count(IN_EP) == 1U);
        CHECK(f.in_buf[0] == 1);
        CHECK(f.in_buf[2] == 3);

        // the completion starts the data written after the discard
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 1);
        CHECK(f.mac.peek(IN_EP)->data()[0] == 6);
        f.deconfigure();
    };

    TEST_CASE("discard drops the data of a failed submit")
    {
        fixture f;
        f.configure();
        f.mac.enqueue_result = result::network_down;
        CHECK(write(f.in, seq(1, 3)) == 3U);
        f.mac.enqueue_result = result::ok;
        f.in.discard();
        CHECK(write(f.in, seq(4, 1)) == 1U);
        CHECK(f.pending_in_size() == 1);
        CHECK(f.mac.peek(IN_EP)->data()[0] == 4);
        f.deconfigure();
    };

    TEST_CASE("not running: nothing is taken")
    {
        fixture f;
        f.func.autostart = false;
        f.configure();
        CHECK(not f.in.running());
        CHECK(write(f.in, seq(1, 3)) == 0U);
        std::span<uint8_t> space;
        CHECK((f.in.begin_write(1, space) == result::not_connected));
        CHECK(space.empty());
        f.in.start();
        CHECK(write(f.in, seq(1, 3)) == 3U);
        CHECK(f.pending_in_size() == 3);
        f.deconfigure();
        CHECK(not f.in.running());
        CHECK(write(f.in, seq(1, 3)) == 0U);
    };

    TEST_CASE("concurrent producer and host deliver every byte once, in order")
    {
        constexpr size_t TOTAL = 2000000;
        constexpr auto STALL_TIMEOUT = std::chrono::seconds(2);
        fixture<byte_in, 3> f;
        f.configure();
        std::atomic<bool> stalled{};
        std::atomic<bool> corrupted{};
        std::atomic<bool> done{};

        std::thread host{
            [&]
            {
                size_t received = 0;
                auto last_progress = std::chrono::steady_clock::now();
                while (received < TOTAL)
                {
                    auto t = f.mac.peek(IN_EP);
                    if (not t.has_value())
                    {
                        if ((std::chrono::steady_clock::now() - last_progress) > STALL_TIMEOUT)
                        {
                            stalled = true;
                            return;
                        }
                        std::this_thread::yield();
                        continue;
                    }
                    last_progress = std::chrono::steady_clock::now();
                    for (size_t i = 0; i < t->size(); ++i)
                    {
                        if (t->data()[i] != static_cast<uint8_t>(received))
                        {
                            corrupted = true;
                            return;
                        }
                        ++received;
                    }
                    f.mac.complete(IN_EP);
                }
                done = true;
            }};

        std::array<uint8_t, 5> chunk{};
        for (size_t sent = 0; (sent < TOTAL) and not stalled and not corrupted;)
        {
            const size_t length = std::min(chunk.size(), TOTAL - sent);
            for (size_t i = 0; i < length; ++i)
            {
                chunk[i] = static_cast<uint8_t>(sent + i);
            }
            const size_t written = f.in.write(std::span<const uint8_t>(chunk.data(), length));
            sent += written;
            if (written < length)
            {
                std::this_thread::yield();
            }
        }
        host.join();
        CHECK(not stalled.load());
        CHECK(not corrupted.load());
        CHECK(done.load());
        // the last transfer may be followed by a ZLP
        f.host_read();
        CHECK(not f.in.in_flight());
        f.deconfigure();
    };
};

// The serial_rx_buffer scenarios, against the OUT stream: the oracle.
SUITE(bulk_out_stream_bytes)
{
    TEST_CASE("a slot in flight is not armed again")
    {
        fixture f;
        f.configure();
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.mac.peek(OUT_EP)->data() == f.out_slot(0));
        CHECK(f.mac.peek(OUT_EP)->size() == SLOT);
        f.out.resume();
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.out.in_flight());

        // slot 0 is published, slot 1 is armed: no free slot is left to arm
        CHECK(f.host_write(seq(1, 3)));
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.mac.peek(OUT_EP)->data() == f.out_slot(1));
        CHECK(f.host_write(seq(4, 2)));
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        f.out.resume();
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        CHECK(f.out.data_count == 2U);
        f.deconfigure();
    };

    TEST_CASE("an unread stream reads as empty")
    {
        fixture f;
        f.configure();
        CHECK(read(f.out).empty());
        CHECK(f.out.front().empty());
        f.deconfigure();
    };

    TEST_CASE("received data is read in order, and frees its slot")
    {
        fixture f;
        f.configure();
        CHECK(f.host_write(seq(1, 3)));
        CHECK(f.host_write(seq(4, 2)));
        CHECK(f.mac.pending_count(OUT_EP) == 0U);

        CHECK(read(f.out, 2) == seq(1, 2));
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        // to the end of the slot
        CHECK(read(f.out) == seq(3, 1));
        // slot 0 is read out, it is received into again while slot 1 is read
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.mac.peek(OUT_EP)->data() == f.out_slot(0));
        CHECK(read(f.out) == seq(4, 2));
        CHECK(read(f.out).empty());
        CHECK(f.host_write(seq(6, 1)));
        CHECK(read(f.out) == seq(6, 1));
        f.deconfigure();
    };

    TEST_CASE("front and consume")
    {
        fixture f;
        f.configure();
        CHECK(f.host_write(seq(1, 4)));
        auto data = f.out.front();
        CHECK(data.size() == 4U);
        CHECK(f.out.front_slot() == 0);
        f.out.consume(1);
        data = f.out.front();
        CHECK(data.size() == 3U);
        CHECK(data[0] == 2);
        f.out.release();
        CHECK(f.out.front().empty());
        f.deconfigure();
    };

    TEST_CASE("an empty completion frees its slot")
    {
        fixture f;
        f.configure();
        CHECK(f.host_write({}));
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.out.slot_state(0) == 0U); // FREE
        CHECK(f.out.data_count == 0U);
        f.deconfigure();
    };

    TEST_CASE("discard drops the received data, and keeps the armed slot armed")
    {
        fixture f;
        f.configure();
        CHECK(f.host_write(seq(1, 3)));
        CHECK(f.mac.peek(OUT_EP)->data() == f.out_slot(1));
        f.out.discard();
        CHECK(read(f.out).empty());
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.host_write(seq(4, 2)));
        CHECK(read(f.out) == seq(4, 2));
        f.deconfigure();
    };

    TEST_CASE("the hook shrinks or drops the received data")
    {
        fixture f;
        std::vector<slot_index> slots;
        f.out.hook = [&](slot_index slot, const std::span<uint8_t>& data)
        {
            slots.push_back(slot);
            // drops 0s, keeps the rest
            size_t kept = 0;
            for (auto b : data)
            {
                if (b != 0)
                {
                    data[kept++] = b;
                }
            }
            return static_cast<bulk::size_type>(kept);
        };
        f.configure();
        CHECK(f.host_write({0, 0}));
        CHECK(f.out.data_count == 0U);
        // the dropped slot is freed, and the next one is armed
        CHECK(f.out.slot_state(0) == 0U); // FREE
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.host_write({1, 0, 2}));
        CHECK(read(f.out) == std::vector<uint8_t>{1, 2});
        CHECK(slots == std::vector<slot_index>{0, 1});
        f.deconfigure();
    };

    TEST_CASE("concurrent host and consumer deliver every byte once, in order")
    {
        constexpr size_t TOTAL = 1000000;
        constexpr auto STALL_TIMEOUT = std::chrono::seconds(2);
        fixture<byte_in, 2, 3> f;
        f.configure();
        std::atomic<bool> stalled{};
        std::atomic<bool> corrupted{};

        std::thread host{
            [&]
            {
                size_t sent = 0;
                size_t chunk = 1;
                auto last_progress = std::chrono::steady_clock::now();
                while (sent < TOTAL)
                {
                    auto t = f.mac.peek(OUT_EP);
                    if (not t.has_value())
                    {
                        if ((std::chrono::steady_clock::now() - last_progress) > STALL_TIMEOUT)
                        {
                            stalled = true;
                            return;
                        }
                        std::this_thread::yield();
                        continue;
                    }
                    last_progress = std::chrono::steady_clock::now();
                    const size_t length = std::min({chunk, size_t{t->size()}, TOTAL - sent});
                    for (size_t i = 0; i < length; ++i)
                    {
                        t->data()[i] = static_cast<uint8_t>(sent + i);
                    }
                    f.mac.complete(OUT_EP, static_cast<uint16_t>(length));
                    sent += length;
                    chunk = (chunk % SLOT) + 1;
                }
            }};

        std::array<uint8_t, 3> buf{};
        auto last_progress = std::chrono::steady_clock::now();
        for (size_t received = 0; received < TOTAL;)
        {
            const auto n = f.out.read(buf);
            if (n == 0)
            {
                if ((std::chrono::steady_clock::now() - last_progress) > STALL_TIMEOUT)
                {
                    stalled = true;
                    break;
                }
                std::this_thread::yield();
                continue;
            }
            last_progress = std::chrono::steady_clock::now();
            for (size_t i = 0; i < n; ++i)
            {
                if (buf[i] != static_cast<uint8_t>(received + i))
                {
                    corrupted = true;
                }
            }
            if (corrupted)
            {
                break;
            }
            received += n;
        }
        host.join();
        CHECK(not stalled.load());
        CHECK(not corrupted.load());
        f.deconfigure();
    };
};

// The bulk stream state machine, with an NCM-shaped formatter.
SUITE(bulk_in_stream_states)
{
    using block_fixture = fixture<block_in>;
    constexpr size_t DG = 2; // datagram size: two fit in a slot (2 + 2 + 2 + 2)

    TEST_CASE("P1/P2: a completion doesn't seal the slot under the producer")
    {
        block_fixture f;
        f.configure();
        CHECK((write_datagram(f.in, DG, 0xA1) == result::ok));
        // the idle endpoint sends it at once, sealed by the commit's claim
        CHECK(f.pending_in_size() == 6);
        CHECK(f.in.seals[0] == 1U);

        std::span<uint8_t> space;
        CHECK((f.in.begin_write(DG, space) == result::ok));
        CHECK(space.data() == f.in_slot(1) + block_in::HEADER);
        // the completion's claim finds the producer busy: nothing to send
        CHECK(f.host_read());
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(f.in.seals[1] == 0U);
        CHECK(not f.in.in_flight());
        std::ranges::fill(space, 0xA2);
        // the commit sends it
        CHECK((f.in.end_write(space) == result::ok));
        CHECK(f.pending_in_size() == 6);
        CHECK(f.in.seals[1] == 1U);
        CHECK(f.host_read());

        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, DG));
        CHECK(fills == std::vector<uint8_t>{0xA1, 0xA2});
        f.deconfigure();
    };

    TEST_CASE("datagrams coalesce while a transfer is in flight, and seal exactly once")
    {
        block_fixture f;
        f.configure();
        CHECK((write_datagram(f.in, DG, 1) == result::ok));
        CHECK((write_datagram(f.in, DG, 2) == result::ok));
        CHECK((write_datagram(f.in, DG, 3) == result::ok));
        // slot 1 is full: the producer seals it, and has no free slot for the next datagram
        CHECK((write_datagram(f.in, DG, 4) == result::resource_unavailable_try_again));
        CHECK(f.in.seals[1] == 1U);
        CHECK(f.in.slot_state(1) == 2U); // SEALED
        // resuming doesn't seal again
        f.in.resume();
        f.in.resume();
        CHECK(f.in.seals[1] == 1U);
        CHECK(f.host_read());
        CHECK(f.in.spaces == 1U);
        CHECK(f.pending_in_size() == 8);
        CHECK((write_datagram(f.in, DG, 4) == result::ok));
        CHECK(f.host_read());
        CHECK(f.host_read());
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(f.in.seals[0] == 2U);
        CHECK(f.in.seals[1] == 1U);
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, DG));
        CHECK(fills == std::vector<uint8_t>{1, 2, 3, 4});
        f.deconfigure();
    };

    TEST_CASE("a datagram larger than a slot is refused")
    {
        block_fixture f;
        f.configure();
        CHECK((write_datagram(f.in, SLOT, 1) == result::message_size));
        CHECK((write_datagram(f.in, DG, 2) == result::ok));
        CHECK(f.pending_in_size() == 6);
        f.deconfigure();
    };

    TEST_CASE("lost wakeup: a commit racing a completion that found nothing ready")
    {
        block_fixture f;
        f.configure();
        CHECK((write_datagram(f.in, DG, 1) == result::ok));
        // the completion runs after the commit's formatter step, before end_write() clears busy:
        // its claim sees the producer busy, releases the token; the commit's claim then sends
        bool injected = false;
        probe() = [&](const char* point)
        {
            if ((std::string(point) == "commit") and not injected)
            {
                injected = true;
                CHECK(f.host_read());
                CHECK(f.mac.pending_count(IN_EP) == 0U);
            }
        };
        CHECK((write_datagram(f.in, DG, 2) == result::ok));
        CHECK(injected);
        CHECK(f.pending_in_size() == 6);
        f.deconfigure();
    };

    TEST_CASE("a failed submit leaves the slot sealed, resume() sends it")
    {
        block_fixture f;
        f.configure();
        f.mac.enqueue_result = result::network_down;
        CHECK((write_datagram(f.in, DG, 1) == result::ok));
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(f.in.slot_state(0) == 2U); // SEALED
        CHECK(not f.in.in_flight());
        // no retry by itself
        f.mac.enqueue_result = result::ok;
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        f.in.resume();
        CHECK(f.pending_in_size() == 6);
        CHECK(f.in.seals[0] == 1U);
        f.deconfigure();
    };

    TEST_CASE("STALL puts the slot back, resume() sends it again")
    {
        block_fixture f;
        f.configure();
        CHECK((write_datagram(f.in, DG, 1) == result::ok));
        CHECK(f.host_read(outcome::STALL));
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(f.in.slot_state(0) == 2U); // SEALED
        CHECK(f.in.spaces == 0U);
        // a commit meanwhile doesn't overtake it
        CHECK((write_datagram(f.in, DG, 2) == result::ok));
        CHECK(f.pending_in_size() == 6);
        CHECK(f.host_read());
        CHECK(f.host_read());
        CHECK(f.in.seals[0] == 1U);
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, DG));
        CHECK(fills == std::vector<uint8_t>{1, 2});
        f.deconfigure();
    };

    TEST_CASE("CANCELLED drops the slot, without sending")
    {
        block_fixture f;
        f.configure();
        CHECK((write_datagram(f.in, DG, 1) == result::ok));
        CHECK((write_datagram(f.in, DG, 2) == result::ok));
        CHECK(f.host_read(outcome::CANCELLED));
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(f.in.slot_state(0) == 0U); // FREE
        CHECK(f.in.spaces == 1U);
        // the assembled data is sent on resume()
        f.in.resume();
        CHECK(f.host_read());
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, DG));
        CHECK(fills == std::vector<uint8_t>{2});
        f.deconfigure();
    };

    TEST_CASE("ZLP rule with a limit")
    {
        // a block of 8: header, 2 datagrams of 1... sized to a multiple of the packet size
        block_fixture f;
        f.in.limit = 9;
        f.configure();
        std::span<uint8_t> space;
        CHECK((f.in.begin_write(4, space) == result::ok));
        CHECK((f.in.end_write(space) == result::ok));
        CHECK(f.pending_in_size() == 8);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 0);
        CHECK(f.host_read());
        // at the limit: no ZLP
        f.in.limit = 8;
        CHECK((f.in.begin_write(4, space) == result::ok));
        CHECK((f.in.end_write(space) == result::ok));
        CHECK(f.host_read());
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(not f.in.zlp_pending());
        f.deconfigure();
    };

    TEST_CASE("stop() between begin_write and end_write: the write is stale")
    {
        block_fixture f;
        f.configure();
        CHECK((write_datagram(f.in, DG, 1, [&] { f.in.stop(); }) == result::connection_reset));
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        f.in.start();
        f.in.resume();
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        // the slot is reused afterwards
        CHECK((write_datagram(f.in, DG, 2) == result::ok));
        CHECK(f.host_read());
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, DG));
        CHECK(fills == std::vector<uint8_t>{2});
        f.deconfigure();
    };

    TEST_CASE("stop() drops the assembled and sealed data, and cancels the transfer")
    {
        block_fixture f;
        f.configure();
        CHECK((write_datagram(f.in, DG, 1) == result::ok));
        CHECK((write_datagram(f.in, DG, 2) == result::ok));
        f.in.stop();
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(not f.in.in_flight());
        CHECK(f.in.slot_state(0) == 0U); // FREE
        CHECK(not f.in.has_data());
        CHECK((write_datagram(f.in, DG, 3) == result::not_connected));
        f.in.start();
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK((write_datagram(f.in, DG, 3) == result::ok));
        CHECK(f.host_read());
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, DG));
        CHECK(fills == std::vector<uint8_t>{3});
        f.deconfigure();
    };

    TEST_CASE("stop() racing a claim: the claimed transfer is sent, its completion passes the "
              "token on")
    {
        block_fixture f;
        f.configure();
        // the stop runs between the claim and the enqueue: its cancel finds nothing in the port
        bool injected = false;
        probe() = [&](const char* point)
        {
            if ((std::string(point) == "seal") and not injected)
            {
                injected = true;
                f.in.stop();
                f.in.start();
            }
        };
        // committed before the stop, claimed, then enqueued after the stop
        CHECK((write_datagram(f.in, DG, 1) == result::ok));
        probe() = {};
        CHECK(injected);
        // it isn't cancelled: it stays in flight
        CHECK(f.mac.pending_count(IN_EP) == 1U);
        CHECK(f.in.in_flight());
        // the data written after the restart waits for it
        CHECK((write_datagram(f.in, DG, 2) == result::ok));
        CHECK(f.mac.pending_count(IN_EP) == 1U);
        // its completion, stale since the stop, passes the token on
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 6);
        CHECK(f.host_read());
        CHECK(not f.in.in_flight());
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, DG));
        CHECK(fills == std::vector<uint8_t>{1, 2});
        f.deconfigure();
    };

    TEST_CASE("stop() racing a claim, with one slot: the next transfer of the slot isn't cancelled")
    {
        // The stop runs between the claim and the enqueue. Then, before the claimer returns from
        // its enqueue, its transfer completes, and new data is sent from the same slot: the
        // claimer must leave that one alone (an endpoint cancel would drop its data).
        fixture<block_in, 1> f;
        f.configure();
        bool stopped = false;
        bool rewritten = false;
        probe() = [&](const char* point)
        {
            if ((std::string(point) == "seal") and not stopped)
            {
                stopped = true;
                f.in.stop();
                f.in.start();
            }
        };
        f.mac.on_enqueue = [&](address)
        {
            if (not stopped or rewritten)
            {
                return;
            }
            rewritten = true;
            CHECK(f.host_read());
            CHECK(f.in.slot_state(0) == 0U); // FREE
            CHECK((write_datagram(f.in, DG, 2) == result::ok));
        };
        CHECK((write_datagram(f.in, DG, 1) == result::ok));
        probe() = {};
        f.mac.on_enqueue = {};
        CHECK(rewritten);
        CHECK(f.mac.pending_count(IN_EP) == 1U);
        CHECK(f.in.in_flight());
        CHECK(f.host_read());
        CHECK(not f.in.in_flight());
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, DG));
        CHECK(fills == std::vector<uint8_t>{1, 2});
        f.deconfigure();
    };

    TEST_CASE("discard() between begin_write and end_write: the write is stale")
    {
        block_fixture f;
        f.configure();
        CHECK((write_datagram(f.in, DG, 1, [&] { f.in.discard(); }) == result::connection_reset));
        CHECK((write_datagram(f.in, DG, 2) == result::ok));
        CHECK(f.host_read());
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, DG));
        CHECK(fills == std::vector<uint8_t>{2});
        f.deconfigure();
    };

    TEST_CASE("discard() with queued slots and a write in progress: the order is kept after it")
    {
        // in flight, sealed, and assembling: the discard leaves a hole in the ring
        fixture<block_in, 3> f;
        f.configure();
        constexpr size_t FULL = SLOT - block_in::HEADER - block_in::TRAILER;
        CHECK((write_datagram(f.in, FULL, 1) == result::ok));
        CHECK((write_datagram(f.in, FULL, 2) == result::ok));
        CHECK((write_datagram(f.in, FULL, 3, [&] { f.in.discard(); }) == result::connection_reset));
        CHECK((write_datagram(f.in, FULL, 4) == result::ok));
        CHECK((write_datagram(f.in, FULL, 5) == result::ok));
        while (f.host_read())
        {
        }
        CHECK(not f.in.in_flight());
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, FULL));
        CHECK(fills == std::vector<uint8_t>{1, 4, 5});
        f.deconfigure();
    };

    TEST_CASE("forced interleavings: a completion at every step of the producer")
    {
        // A reference run counts the probe points; then for each point, a run injects the host's
        // completion of the transfer in flight right there. Every run must deliver every
        // datagram once, in order, each block sealed once.
        constexpr uint8_t DATAGRAMS = 7;
        auto run = [&](size_t inject_at, size_t* probes) -> bool
        {
            block_fixture f;
            f.configure();
            size_t count = 0;
            probe() = [&](const char*)
            {
                if (count++ == inject_at)
                {
                    f.host_read();
                }
            };
            f.mac.on_enqueue = [&](address)
            {
                probe_at("enqueue");
            };
            for (uint8_t dg = 1; dg <= DATAGRAMS;)
            {
                auto res = write_datagram(f.in, DG, dg);
                if (res == result::ok)
                {
                    dg++;
                }
                else if ((res != result::resource_unavailable_try_again) or not f.host_read())
                {
                    // full, and nothing in flight: stuck
                    return false;
                }
            }
            probe() = {};
            f.mac.on_enqueue = {};
            while (f.host_read())
            {
            }
            *probes = count;
            std::vector<uint8_t> fills;
            const bool ok = decode_blocks(f.sent, fills, DG) and (fills == seq(1, DATAGRAMS)) and
                            not f.in.in_flight();
            f.deconfigure();
            return ok;
        };
        size_t total = 0;
        CHECK(run(std::numeric_limits<size_t>::max(), &total));
        CHECK(total > 20U);
        size_t failures = 0;
        for (size_t at = 0; at < total; ++at)
        {
            size_t probes = 0;
            if (not run(at, &probes))
            {
                ++failures;
            }
        }
        CHECK(failures == 0U);
    };

    TEST_CASE("forced interleavings: a stop and restart at every step of the producer")
    {
        // Sent once at most, in order, each block sealed once; the datagrams written after the
        // restart are all sent; nothing stays in flight.
        constexpr uint8_t DATAGRAMS = 7;
        auto run = [&](size_t inject_at, size_t* probes) -> bool
        {
            block_fixture f;
            f.configure();
            size_t count = 0;
            uint8_t dg = 1;
            uint8_t restarted_at = 0;
            probe() = [&](const char*)
            {
                if (count++ == inject_at)
                {
                    f.in.stop();
                    f.in.start();
                    restarted_at = dg;
                }
            };
            f.mac.on_enqueue = [&](address)
            {
                probe_at("enqueue");
            };
            for (size_t attempts = 0; dg <= DATAGRAMS; ++attempts)
            {
                if (attempts > 100)
                {
                    return false;
                }
                auto res = write_datagram(f.in, DG, dg);
                if ((res == result::ok) or (res == result::connection_reset))
                {
                    dg++;
                }
                else if ((res != result::resource_unavailable_try_again) or not f.host_read())
                {
                    return false;
                }
            }
            probe() = {};
            f.mac.on_enqueue = {};
            while (f.host_read())
            {
            }
            *probes = count;
            std::vector<uint8_t> fills;
            bool ok = decode_blocks(f.sent, fills, DG) and not f.in.in_flight();
            for (size_t i = 1; ok and (i < fills.size()); ++i)
            {
                ok = fills[i] > fills[i - 1];
            }
            for (uint8_t d = restarted_at + 1; ok and (d <= DATAGRAMS); ++d)
            {
                ok = std::ranges::find(fills, d) != fills.end();
            }
            ok = ok and ((restarted_at != 0) or (fills == seq(1, DATAGRAMS)));
            f.deconfigure();
            return ok;
        };
        size_t total = 0;
        CHECK(run(std::numeric_limits<size_t>::max(), &total));
        size_t failures = 0;
        for (size_t at = 0; at < total; ++at)
        {
            size_t probes = 0;
            if (not run(at, &probes))
            {
                ++failures;
            }
        }
        CHECK(failures == 0U);
    };

    TEST_CASE("concurrent datagram producer and host: every datagram once, in order")
    {
        constexpr size_t TOTAL = 300000;
        constexpr auto STALL_TIMEOUT = std::chrono::seconds(2);
        fixture<block_in, 3> f;
        f.configure();
        std::atomic<bool> stalled{};
        std::atomic<bool> corrupted{};
        std::atomic<bool> producing{true};

        std::thread host{
            [&]
            {
                size_t received = 0;
                auto last_progress = std::chrono::steady_clock::now();
                while (received < TOTAL)
                {
                    auto t = f.mac.peek(IN_EP);
                    if (not t.has_value())
                    {
                        if (not producing and
                            ((std::chrono::steady_clock::now() - last_progress) > STALL_TIMEOUT))
                        {
                            stalled = true;
                            return;
                        }
                        std::this_thread::yield();
                        continue;
                    }
                    last_progress = std::chrono::steady_clock::now();
                    std::vector<uint8_t> fills;
                    if (not decode_blocks({std::vector<uint8_t>(t->data(), t->data() + t->size())},
                                          fills, DG))
                    {
                        corrupted = true;
                        return;
                    }
                    for (auto b : fills)
                    {
                        if (b != static_cast<uint8_t>(received++))
                        {
                            corrupted = true;
                            return;
                        }
                    }
                    f.mac.complete(IN_EP);
                }
            }};

        auto last_progress = std::chrono::steady_clock::now();
        for (size_t sent = 0; (sent < TOTAL) and not corrupted and not stalled;)
        {
            auto res = write_datagram(f.in, DG, static_cast<uint8_t>(sent));
            if (res == result::ok)
            {
                ++sent;
                last_progress = std::chrono::steady_clock::now();
            }
            else if ((std::chrono::steady_clock::now() - last_progress) > STALL_TIMEOUT)
            {
                stalled = true;
            }
            else
            {
                std::this_thread::yield();
            }
        }
        producing = false;
        host.join();
        CHECK(not stalled.load());
        CHECK(not corrupted.load());
        f.deconfigure();
    };
};

SUITE(bulk_out_stream_states)
{
    TEST_CASE("CANCELLED and STALL free the slot without receiving again, resume() does")
    {
        fixture f;
        f.configure();
        CHECK(f.host_write(seq(1, 2), outcome::CANCELLED));
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        CHECK(not f.out.in_flight());
        f.out.resume();
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.host_write(seq(1, 2), outcome::STALL));
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        CHECK(read(f.out).empty());
        f.out.resume();
        CHECK(f.host_write(seq(1, 2)));
        CHECK(read(f.out) == seq(1, 2));
        f.deconfigure();
    };

    TEST_CASE("a failed receive isn't retried, resume() arms")
    {
        fixture f;
        f.mac.enqueue_result = result::network_down;
        f.configure();
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        CHECK(not f.out.in_flight());
        f.mac.enqueue_result = result::ok;
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        f.out.resume();
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        f.deconfigure();
    };

    TEST_CASE("stop() with a held slot: revoked, not received into until released")
    {
        fixture f;
        f.configure();
        CHECK(f.host_write(seq(1, 2)));
        auto held = f.out.front();
        CHECK(held.size() == 2U);
        CHECK(f.out.front_slot() == 0);
        // slot 1 is receiving
        CHECK(f.mac.peek(OUT_EP)->data() == f.out_slot(1));
        f.out.stop();
        // the reception is cancelled, the held slot is still the consumer's
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        CHECK(f.out.slot_state(0) == 3U); // HELD
        CHECK(held[0] == 1);
        f.out.start();
        // the held slot isn't received into
        CHECK(f.mac.peek(OUT_EP)->data() == f.out_slot(1));
        CHECK(f.host_write(seq(3, 2)));
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        // front() lets go of the revoked slot (and receives into it), and returns the next one
        auto next = f.out.front();
        CHECK(next.size() == 2U);
        CHECK(next[0] == 3);
        CHECK(f.out.front_slot() == 1);
        CHECK(f.mac.peek(OUT_EP)->data() == f.out_slot(0));
        f.deconfigure();
    };

    TEST_CASE("stop() drops the received data, a release of the revoked slot is harmless")
    {
        fixture<byte_in, 2, 3> f;
        f.configure();
        CHECK(f.host_write(seq(1, 2)));
        CHECK(f.host_write(seq(3, 2)));
        CHECK(f.out.front().size() == 2U);
        f.out.stop();
        f.out.release();
        f.out.start();
        CHECK(read(f.out).empty());
        CHECK(f.host_write(seq(5, 2)));
        CHECK(read(f.out) == seq(5, 2));
        f.deconfigure();
    };

    TEST_CASE("forced interleavings: a stop and restart at every step of the consumer")
    {
        // the data received after the restart is read intact, in order
        constexpr size_t CHUNKS = 6;
        auto run = [&](size_t inject_at, size_t* probes) -> bool
        {
            fixture f;
            f.configure();
            size_t count = 0;
            bool restarted = false;
            probe() = [&](const char*)
            {
                if (count++ == inject_at)
                {
                    f.out.stop();
                    f.out.start();
                    restarted = true;
                }
            };
            f.mac.on_enqueue = [&](address)
            {
                probe_at("enqueue");
            };
            std::vector<uint8_t> got;
            for (size_t i = 0; i < CHUNKS; ++i)
            {
                if (not f.host_write(seq(static_cast<uint8_t>(i * 2), 2)))
                {
                    f.out.resume();
                    f.host_write(seq(static_cast<uint8_t>(i * 2), 2));
                }
                auto data = f.out.front();
                probe_at("between");
                got.insert(got.end(), data.begin(), data.end());
                f.out.consume(data.size());
            }
            probe() = {};
            f.mac.on_enqueue = {};
            *probes = count;
            // consecutive pairs, ascending; complete if nothing was restarted
            bool ok = (got.size() % 2) == 0;
            for (size_t i = 0; ok and (i < got.size()); i += 2)
            {
                ok = (got[i + 1] == got[i] + 1) and ((i == 0) or (got[i] > got[i - 1]));
            }
            ok = ok and (restarted or (got == seq(0, CHUNKS * 2)));
            ok = ok and (f.mac.pending_count(OUT_EP) <= 1U);
            f.deconfigure();
            ok = ok and not f.out.in_flight();
            return ok;
        };
        size_t total = 0;
        CHECK(run(std::numeric_limits<size_t>::max(), &total));
        size_t failures = 0;
        for (size_t at = 0; at < total; ++at)
        {
            size_t probes = 0;
            if (not run(at, &probes))
            {
                ++failures;
            }
        }
        CHECK(failures == 0U);
    };
};

// D5: the stream doesn't retry a failed transfer, the owner does, when no other trigger covers it
SUITE(bulk_stream_retries)
{
    TEST_CASE("IN: the hook is called once per failed submit, after the token is released, and "
              "the owner's resume() sends the data")
    {
        fixture f;
        f.configure();
        f.in.on_retry_needed_fn = [&]
        {
            CHECK(not f.in.in_flight());
        };
        f.mac.enqueue_result = result::not_enough_memory;
        CHECK(write(f.in, seq(1, 3)) == 3U);
        CHECK(f.in.retries_needed == 1U);
        CHECK(f.in.slot_state(0) == 2U); // SEALED
        // the next commit claims the sealed slot, and fails again
        CHECK(write(f.in, seq(4, 2)) == 2U);
        CHECK(f.in.retries_needed == 2U);
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        // the owner's retry
        f.mac.enqueue_result = result::ok;
        f.in.resume();
        CHECK(f.pending_in_size() == 3);
        CHECK(f.host_read());
        CHECK(f.pending_in_size() == 2);
        CHECK(f.host_read());
        CHECK((f.sent == std::vector<std::vector<uint8_t>>{seq(1, 3), seq(4, 2)}));
        CHECK(f.in.retries_needed == 2U);
        f.deconfigure();
    };

    TEST_CASE("IN: a ZLP that fails in the completion context calls the hook")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, SLOT)) == SLOT);
        f.mac.enqueue_result = result::io_error;
        CHECK(f.host_read());
        CHECK(f.in.retries_needed == 1U);
        CHECK(f.in.zlp_pending());
        f.mac.enqueue_result = result::ok;
        f.in.resume();
        CHECK(f.pending_in_size() == 0);
        CHECK(f.host_read());
        CHECK(not f.in.in_flight());
        f.deconfigure();
    };

    TEST_CASE("the hook isn't called for the results that another trigger covers")
    {
        for (const result res :
             {result(result::connection_reset), result(result::operation_not_permitted),
              result(result::no_such_device)})
        {
            fixture f;
            f.configure();
            f.mac.enqueue_result = res;
            CHECK(write(f.in, seq(1, 3)) == 3U);
            CHECK(f.mac.pending_count(IN_EP) == 0U);
            // the OUT completion re-arms, and fails
            CHECK(f.host_write(seq(1, 2)));
            CHECK(f.mac.pending_count(OUT_EP) == 0U);
            CHECK(f.in.retries_needed == 0U);
            CHECK(f.out.retries_needed == 0U);
            f.mac.enqueue_result = result::ok;
            f.deconfigure();
        }
    };

    TEST_CASE("the hook isn't called once the stream is stopped")
    {
        fixture<block_in> f;
        f.configure();
        // stopped between the claim and the failed enqueue
        bool injected = false;
        probe() = [&](const char* point)
        {
            if ((std::string(point) == "seal") and not injected)
            {
                injected = true;
                f.in.stop();
            }
        };
        f.mac.enqueue_result = result::not_enough_memory;
        CHECK((write_datagram(f.in, 2, 1) == result::ok));
        probe() = {};
        CHECK(injected);
        CHECK(not f.in.in_flight());
        CHECK(f.in.retries_needed == 0U);
        f.mac.enqueue_result = result::ok;
        f.deconfigure();
    };

    TEST_CASE("a transfer that fails while running is told to the owner, whose resume() continues")
    {
        for (const auto failure : {outcome::CANCELLED, outcome::STALL})
        {
            fixture f;
            f.configure();
            CHECK(write(f.in, seq(1, 3)) == 3U);
            CHECK(write(f.in, seq(4, 2)) == 2U);
            const auto check_token = [&]
            {
                CHECK(not f.in.in_flight());
            };
            f.in.on_retry_needed_fn = check_token;
            CHECK(f.host_read(failure));
            CHECK(f.in.retries_needed == 1U);
            CHECK(f.mac.pending_count(IN_EP) == 0U);
            f.in.resume();
            // a cancelled slot is dropped, a stalled one is sent again
            CHECK(f.pending_in_size() == ((failure == outcome::STALL) ? 3 : 2));

            CHECK(f.host_write(seq(1, 2), failure));
            CHECK(f.out.retries_needed == 1U);
            CHECK(f.mac.pending_count(OUT_EP) == 0U);
            f.out.resume();
            CHECK(f.mac.pending_count(OUT_EP) == 1U);
            CHECK(f.host_write(seq(1, 2)));
            CHECK(f.out.retries_needed == 1U);
            f.deconfigure();
        }
    };

    TEST_CASE("the transfers that a stop or a close cancels aren't told as failed")
    {
        for (const bool late : {false, true})
        {
            for (const bool restart : {false, true})
            {
                fixture f;
                f.configure();
                CHECK(write(f.in, seq(1, 3)) == 3U);
                f.mac.late_cancellations = late;
                f.in.stop();
                f.out.stop();
                f.mac.late_cancellations = false;
                if (restart)
                {
                    f.in.start();
                    f.out.start();
                }
                for (const auto& p : f.mac.take_late())
                {
                    f.mac.report(p.addr,
                                 transfer(p.xfer.data(), 0, outcome::CANCELLED, p.xfer.endpoint()));
                }
                CHECK(f.in.retries_needed == 0U);
                CHECK(f.out.retries_needed == 0U);
                CHECK(f.mac.pending_count(OUT_EP) == (restart ? 1U : 0U));
                f.deconfigure();
                CHECK(f.in.retries_needed == 0U);
                CHECK(f.out.retries_needed == 0U);
            }
        }
    };

    TEST_CASE("OUT: a failed arm calls the hook, in each context, and the owner's resume() arms")
    {
        fixture f;
        f.mac.enqueue_result = result::not_enough_memory;
        // the device context: start()
        f.configure();
        CHECK(f.out.retries_needed == 1U);
        f.mac.enqueue_result = result::ok;
        f.out.resume();
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        // the completion context
        f.mac.enqueue_result = result::not_enough_memory;
        CHECK(f.host_write(seq(1, 2)));
        CHECK(f.out.retries_needed == 2U);
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        // the consumer's release, with both slots free: no reception, it fails again
        CHECK(read(f.out) == seq(1, 2));
        CHECK(f.out.retries_needed == 3U);
        f.mac.enqueue_result = result::ok;
        f.out.resume();
        CHECK(f.host_write(seq(3, 2)));
        CHECK(read(f.out) == seq(3, 2));
        CHECK(f.out.retries_needed == 3U);
        CHECK(f.in.retries_needed == 0U);
        f.deconfigure();
    };
};

SUITE(bulk_stream_buffers)
{
    TEST_CASE("the buffer and its slots must be USB transfer aligned")
    {
        constexpr size_t ALIGNMENT = c2usb::USB_TRANSFER_ALIGNMENT;
        using storage = std::array<uint8_t, 4 * ALIGNMENT>;
        C2USB_USB_TRANSFER_ALIGN(storage, buffer){};
        const std::span<uint8_t> whole{buffer};
        const auto construct = [](const std::span<uint8_t>& memory)
        {
            return test::aborts([&] { byte_out out{memory, 2}; });
        };
        CHECK(not construct(whole));
        CHECK(not construct(whole.subspan(ALIGNMENT, 2 * ALIGNMENT)));
#ifndef NDEBUG
        // misaligned start
        CHECK(construct(whole.subspan(1, 2 * ALIGNMENT)));
        // aligned start, but the second slot isn't
        CHECK(construct(whole.first(3 * ALIGNMENT)));
#endif
    };
};

// Completions that arrive after the endpoint's close
SUITE(bulk_stream_late_completions)
{
    TEST_CASE("same configuration: the late cancellation is accounted, and starts the reopened "
              "stream")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, 3)) == 3U);
        // the driver reports the close's cancellations late
        f.mac.late_cancellations = true;
        f.func.reopen(f.iface());
        f.mac.late_cancellations = false;
        auto late = f.mac.take_late();
        CHECK(late.size() == 2U);
        // the buffers of the transfers in flight aren't reused before their report
        CHECK(f.out.in_flight());
        CHECK(f.in.in_flight());
        CHECK(f.mac.pending_count(OUT_EP) == 0U);
        CHECK(write(f.in, seq(4, 2)) == 2U);
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        // the late reports arrive in the same configuration: the streams account for them,
        // and start
        for (const auto& p : late)
        {
            f.mac.report(p.addr, transfer(p.xfer.data(), 0, outcome::CANCELLED, p.xfer.endpoint()));
        }
        CHECK(not f.out.in_flight() or (f.mac.pending_count(OUT_EP) == 1U));
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.pending_in_size() == 2);
        CHECK(f.mac.peek(IN_EP)->data()[0] == 4);
        f.deconfigure();
    };

    TEST_CASE("same configuration: a report the port drops while closed is accounted")
    {
        fixture f;
        f.configure();
        f.mac.late_cancellations = true;
        f.func.close(f.iface());
        f.mac.late_cancellations = false;
        auto late = f.mac.take_late();
        CHECK(late.size() == 1U);
        CHECK(f.out.in_flight());
        // the port drops it, as the endpoint is closed: still reported to the stream
        f.mac.drop(late[0].addr, late[0].xfer);
        CHECK(not f.out.in_flight());
        f.func.open(f.iface());
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.host_write(seq(1, 2)));
        CHECK(read(f.out) == seq(1, 2));
        f.deconfigure();
    };

    TEST_CASE("new configuration: the attach reclaims, the stale report is dropped")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, 3)) == 3U);
        f.mac.late_cancellations = true;
        f.deconfigure();
        f.mac.late_cancellations = false;
        auto late = f.mac.take_late();
        CHECK(late.size() == 2U);
        CHECK(f.out.in_flight());
        CHECK(f.in.in_flight());
        f.configure();
        // reclaimed: both stream work in the new configuration
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(write(f.in, seq(4, 2)) == 2U);
        CHECK(f.pending_in_size() == 2);
        // the stale reports don't reach the streams
        for (const auto& p : late)
        {
            f.mac.report(p.addr, p.xfer);
        }
        CHECK(f.mac.pending_count(OUT_EP) == 1U);
        CHECK(f.out.in_flight());
        CHECK(f.in.in_flight());
        CHECK(f.host_write(seq(1, 2)));
        CHECK(read(f.out) == seq(1, 2));
        CHECK(f.host_read());
        CHECK(f.sent.back() == seq(4, 2));
        f.deconfigure();
    };

    TEST_CASE("new configuration: a submitter between its claim and its enqueue leaves the "
              "reclaimed stream alone")
    {
        fixture<block_in> f;
        f.configure();
        // the claim seals, then the configuration changes before it enqueues
        bool injected = false;
        probe() = [&](const char* point)
        {
            if ((std::string(point) == "seal") and not injected)
            {
                injected = true;
                f.deconfigure();
                f.configure();
            }
        };
        std::span<uint8_t> space;
        CHECK((f.in.begin_write(2, space) == result::ok));
        // committed before the reconfiguration, dropped by it
        CHECK((f.in.end_write(space) == result::ok));
        probe() = {};
        CHECK(injected);
        // the claimer's enqueue failed on the stale handle, and didn't release the new token
        CHECK(f.mac.pending_count(IN_EP) == 0U);
        CHECK(not f.in.in_flight());
        CHECK((write_datagram(f.in, 2, 7) == result::ok));
        CHECK(f.in.in_flight());
        CHECK(f.host_read());
        std::vector<uint8_t> fills;
        CHECK(decode_blocks(f.sent, fills, 2));
        CHECK(fills == std::vector<uint8_t>{7});
        f.deconfigure();
    };

#ifndef NDEBUG
    TEST_CASE("debug: a transfer that the port never reports is caught at the third reopen")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, 3)) == 3U);
        // the port loses the cancellations of the close: the streams keep waiting for them
        f.mac.late_cancellations = true;
        auto reopen = [&](unsigned times)
        {
            for (unsigned i = 0; i < times; ++i)
            {
                f.func.reopen(f.iface());
                std::ignore = f.mac.take_late();
            }
        };
        // a late report may still be due at the second reopen
        CHECK(not test::aborts([&] { reopen(bulk::LOST_REPORT_CLOSES - 1); }));
        CHECK(test::aborts([&] { reopen(bulk::LOST_REPORT_CLOSES); }));
        f.mac.late_cancellations = false;
        f.deconfigure();
    };

    TEST_CASE("debug: late reports and a preempted submitter across reopens aren't caught")
    {
        // the late reports arrive after the second reopen
        CHECK(not test::aborts(
            []
            {
                fixture f;
                f.configure();
                CHECK(write(f.in, seq(1, 3)) == 3U);
                f.mac.late_cancellations = true;
                f.func.reopen(f.iface());
                auto late = f.mac.take_late();
                f.func.reopen(f.iface());
                f.mac.late_cancellations = false;
                for (const auto& p : late)
                {
                    f.mac.report(p.addr,
                                 transfer(p.xfer.data(), 0, outcome::CANCELLED, p.xfer.endpoint()));
                }
                for (unsigned i = 0; i < bulk::LOST_REPORT_CLOSES; ++i)
                {
                    f.func.reopen(f.iface());
                }
                f.deconfigure();
            }));
        // a submitter that took the token, then is preempted across the reopens, before its
        // enqueue: its transfer is sent on the reopened endpoint
        CHECK(not test::aborts(
            []
            {
                fixture<block_in> f;
                f.configure();
                bool injected = false;
                probe() = [&](const char* point)
                {
                    if ((std::string(point) == "seal") and not injected)
                    {
                        injected = true;
                        for (unsigned i = 0; i <= bulk::LOST_REPORT_CLOSES; ++i)
                        {
                            f.func.reopen(f.iface());
                        }
                    }
                };
                std::ignore = write_datagram(f.in, 2, 7);
                probe() = {};
                if (not injected or not f.host_read())
                {
                    std::abort();
                }
                f.func.reopen(f.iface());
                f.deconfigure();
            }));
    };
#endif

    TEST_CASE("a foreign or duplicate completion is ignored")
    {
        fixture f;
        f.configure();
        CHECK(write(f.in, seq(1, 3)) == 3U);
        const auto t = *f.mac.peek(IN_EP);
        std::array<uint8_t, 4> foreign{};
        f.mac.report(IN_EP, transfer(foreign.data(), 4, outcome::SUCCESS, t.endpoint()));
        CHECK(f.in.in_flight());
        CHECK(f.host_read());
        CHECK(not f.in.in_flight());
        // the same report again
        f.mac.report(IN_EP, transfer(t.data(), t.size(), outcome::SUCCESS, t.endpoint()));
        CHECK(not f.in.in_flight());
        CHECK(f.in.spaces == 1U);
        f.deconfigure();
    };
};

SUITE(cdc_acm_function)
{
    TEST_CASE("the data endpoints are streamed, started with the data interface, and resumed "
              "with the bus")
    {
        constexpr address OUT{0x01};
        constexpr address IN{0x81};
        test::fake_mac mac;
        test::acm_serial acm;
        const auto cfg = usb::df::config::make_config(
            usb::df::config::header(usb::df::config::power::bus(100)),
            acm.config_entry(usb::speed::FULL, OUT, IN, address(0x82)));
        const auto cfg_view = usb::df::config::view(cfg);
        CHECK(cfg_view.endpoints().at(OUT).is_stream());
        CHECK(cfg_view.endpoints().at(IN).is_stream());
        CHECK(not cfg_view.endpoints().at(address(0x82)).is_stream());

        mac.set_config(cfg_view);
        for (const auto& iface : cfg_view.interfaces())
        {
            iface.function().init(iface, &mac);
        }
        // started once the data interface is enabled: receiving
        CHECK(acm.rx.running());
        CHECK(acm.tx.running());
        CHECK(mac.pending_count(OUT) == 1U);
        CHECK(mac.peek(OUT)->size() == 64);

        // not sent while suspended, the bus resume retries
        mac.enqueue_result = result::network_down;
        CHECK(acm.tx.write(seq(1, 3)) == 3U);
        CHECK(mac.pending_count(IN) == 0U);
        mac.enqueue_result = result::ok;
        static_cast<usb::df::function&>(acm).power_state_change(usb::power::state::L0_ON, false);
        CHECK(mac.pending_count(IN) == 1U);
        CHECK(mac.peek(IN)->size() == 3);

        // stopped before the endpoints are closed
        for (const auto& iface : cfg_view.interfaces().reverse())
        {
            iface.function().deinit(iface);
        }
        mac.set_config({});
        CHECK(not acm.rx.running());
        CHECK(not acm.tx.running());
        CHECK(not acm.rx.in_flight());
        CHECK(not acm.tx.in_flight());
        CHECK(mac.pending_count(OUT) == 0U);
        CHECK(mac.pending_count(IN) == 0U);
    };
};
