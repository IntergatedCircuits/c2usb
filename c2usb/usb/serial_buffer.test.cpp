// SPDX-License-Identifier: MPL-2.0
#include "usb/serial_buffer.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include "test_framework.hpp"

namespace
{
constexpr size_t SIDE = 8;

struct tx_fixture
{
    std::array<uint8_t, 2 * SIDE> storage{};
    usb::serial_tx_buffer buf{std::span<uint8_t>(storage)};
    std::array<uint8_t, 2 * SIDE> data{};

    tx_fixture()
    {
        for (size_t i = 0; i < data.size(); ++i)
        {
            data[i] = static_cast<uint8_t>(i + 1);
        }
    }

    std::optional<std::span<const uint8_t>> write(size_t offset, size_t length, size_t* written)
    {
        *written = length;
        return buf.write(data.data() + offset, written);
    }

    [[nodiscard]] const uint8_t* side(size_t i) const { return storage.data() + (i * SIDE); }
};

struct rx_fixture
{
    std::array<uint8_t, 2 * SIDE> storage{};
    usb::serial_rx_buffer buf{std::span<uint8_t>(storage)};
    uint8_t next_byte{1};

    /// @brief  Fill the first bytes of an armed side, as the endpoint would.
    std::span<uint8_t> receive(const std::span<uint8_t>& side, size_t length)
    {
        auto rx = side.first(length);
        for (auto& b : rx)
        {
            b = next_byte++;
        }
        return rx;
    }

    [[nodiscard]] uint8_t* side(size_t i) { return storage.data() + (i * SIDE); }
};

/// @brief  An endpoint that holds one transfer at a time, like the MACs.
class fake_in_endpoint
{
  public:
    bool send(const std::span<const uint8_t>& data)
    {
        const std::scoped_lock lock{mutex_};
        if (in_flight_.has_value())
        {
            return false;
        }
        in_flight_ = data;
        return true;
    }
    /// @brief  Complete the transfer in flight: the busy state ends before the callback.
    std::optional<std::span<const uint8_t>> complete()
    {
        const std::scoped_lock lock{mutex_};
        return std::exchange(in_flight_, std::nullopt);
    }

  private:
    std::mutex mutex_;
    std::optional<std::span<const uint8_t>> in_flight_;
};
} // namespace

SUITE(serial_tx_buffer)
{
    TEST_CASE("first write starts a transfer, next write is queued")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, 3, &n);
        CHECK(n == 3);
        CHECK(tx.has_value());
        CHECK(tx->data() == f.side(0));
        CHECK(tx->size() == 3);

        // side 0 is in flight, this goes to side 1 without starting a transfer
        auto tx2 = f.write(3, 2, &n);
        CHECK(n == 2);
        CHECK(not tx2.has_value());

        // completion starts the queued side
        auto next = f.buf.advance(*tx, false);
        CHECK(next.has_value());
        CHECK(next->data() == f.side(1));
        CHECK(next->size() == 2);
        CHECK(next->front() == 4);

        CHECK(not f.buf.advance(*next, false).has_value());

        // both sides free again: a new write starts immediately
        auto tx3 = f.write(5, 1, &n);
        CHECK(tx3.has_value());
    };

    TEST_CASE("full side 0 followed by a ZLP releases side 0")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, SIDE, &n);
        CHECK(n == SIDE);
        CHECK(tx.has_value());

        // the ZLP span points at the end of side 0, which is the start of side 1
        auto zlp = f.buf.advance(*tx, true);
        CHECK(zlp.has_value());
        CHECK(zlp->empty());
        CHECK(zlp->data() == f.side(1));

        CHECK(not f.buf.advance(*zlp, false).has_value());

        // both sides must be free: a write starts a side, the next one queues in the other
        auto tx2 = f.write(1, 2, &n);
        CHECK(tx2.has_value());
        CHECK(tx2->size() == 2);
        auto tx3 = f.write(3, 2, &n);
        CHECK(not tx3.has_value());
        auto next = f.buf.advance(*tx2, false);
        CHECK(next.has_value());
        CHECK(next->data() != tx2->data());
        CHECK(next->size() == 2);
        CHECK(next->front() == 4);
    };

    TEST_CASE("data written while a ZLP is pending is sent after it")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, SIDE, &n);
        auto zlp = f.buf.advance(*tx, true);
        CHECK(zlp.has_value() and zlp->empty());

        auto tx2 = f.write(0, 3, &n);
        CHECK(not tx2.has_value());

        auto next = f.buf.advance(*zlp, false);
        CHECK(next.has_value());
        CHECK(next->data() == f.side(1));
        CHECK(next->size() == 3);
    };

    TEST_CASE("no ZLP when more data is queued")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, SIDE, &n);
        CHECK(not f.write(0, 1, &n).has_value());
        auto next = f.buf.advance(*tx, true);
        CHECK(next.has_value());
        CHECK(next->size() == 1);
    };

    TEST_CASE("cancel_consume lets the next write restart the transfer")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, 2, &n);
        CHECK(tx.has_value());
        f.buf.cancel_consume(*tx);

        auto tx2 = f.write(2, 2, &n);
        CHECK(tx2.has_value());
        CHECK(tx2->data() == f.side(0));
        CHECK(tx2->size() == 4);
    };

    TEST_CASE("cancelled ZLP doesn't resend the data")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, SIDE, &n);
        auto zlp = f.buf.advance(*tx, true);
        CHECK(zlp.has_value() and zlp->empty());
        f.buf.cancel_consume(*zlp);

        auto tx2 = f.write(0, 1, &n);
        CHECK(tx2.has_value());
        CHECK(tx2->size() == 1);
    };

    TEST_CASE("full buffer accepts no more data")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, SIDE, &n);
        CHECK(not f.write(0, SIDE + 1, &n).has_value());
        CHECK(n == SIDE);
        CHECK(not f.write(0, 1, &n).has_value());
        CHECK(n == 0);
        auto next = f.buf.advance(*tx, false);
        CHECK(next.has_value());
        CHECK(next->size() == SIDE);
    };

    TEST_CASE("a write restarts the transfer, even when both sides are full")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, SIDE, &n);
        CHECK(not f.write(0, SIDE, &n).has_value());
        auto next = f.buf.advance(*tx, false);
        CHECK(next.has_value());
        CHECK(next->size() == SIDE);
        // the side behind the one started fills up, then sending the started one fails
        CHECK(not f.write(0, SIDE, &n).has_value());
        CHECK(n == SIDE);
        f.buf.cancel_consume(*next);

        // nothing fits, but the next write must start the front side again
        auto tx2 = f.write(0, 1, &n);
        CHECK(n == 0U);
        CHECK(tx2.has_value());
        CHECK(tx2->data() == next->data());
        CHECK(tx2->size() == SIDE);
    };

    TEST_CASE("discard keeps the transfer in flight, and drops the queued data")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, 3, &n);
        CHECK(tx.has_value());
        CHECK(not f.write(3, 2, &n).has_value());
        f.buf.discard();

        // the endpoint still owns side 0: a write may not start, nor overwrite it
        auto tx2 = f.write(5, 1, &n);
        CHECK(n == 1U);
        CHECK(not tx2.has_value());
        CHECK(f.storage[0] == 1);
        CHECK(f.storage[2] == 3);

        // the completion starts the data written after the discard
        auto next = f.buf.advance(*tx, false);
        CHECK(next.has_value());
        CHECK(next->size() == 1);
        CHECK(next->front() == 6);
    };

    TEST_CASE("discard drops the data of a cancelled transfer")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, 3, &n);
        f.buf.cancel_consume(*tx);
        f.buf.discard();
        auto tx2 = f.write(3, 1, &n);
        CHECK(tx2.has_value());
        CHECK(tx2->size() == 1);
        CHECK(tx2->front() == 4);
    };

    TEST_CASE("abort_consume drops the side of a transfer lost to an endpoint close")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, 2, &n);
        CHECK(tx.has_value());
        CHECK(not f.write(2, 3, &n).has_value());

        // the endpoint is closed, the completion of side 0 never comes
        f.buf.abort_consume();

        // the queued data in side 1 is sent by the next write, followed by the new data
        auto tx2 = f.write(5, 1, &n);
        CHECK(tx2.has_value());
        CHECK(tx2->data() == f.side(1));
        CHECK(tx2->size() == 4);
        CHECK(tx2->front() == 3);
        CHECK(tx2->back() == 6);
        CHECK(not f.buf.advance(*tx2, false).has_value());
    };

    TEST_CASE("abort_consume without a transfer in flight keeps the data")
    {
        tx_fixture f;
        size_t n{};
        auto tx = f.write(0, 2, &n);
        f.buf.cancel_consume(*tx);
        f.buf.abort_consume();
        auto tx2 = f.write(2, 1, &n);
        CHECK(tx2.has_value());
        CHECK(tx2->size() == 3);
    };

    TEST_CASE("concurrent producer and consumer deliver every byte once, in order")
    {
        // the producer and the consumer race on the two sides, a missed restart stalls the
        // output, and two sides consumed at once show up as a rejected send;
        // a race window of a few instructions is only hit in some of the runs
        constexpr size_t TOTAL = 5000000;
        constexpr size_t MPS = 4;
        constexpr auto STALL_TIMEOUT = std::chrono::seconds(1);
        std::array<uint8_t, 2 * SIDE> storage{};
        usb::serial_tx_buffer buf{std::span<uint8_t>(storage)};
        fake_in_endpoint ep;
        std::atomic<size_t> rejected_sends{};
        std::atomic<bool> stalled{};
        std::atomic<bool> corrupted{};

        std::thread consumer{[&]
        {
            size_t received = 0;
            auto last_progress = std::chrono::steady_clock::now();
            while (received < TOTAL)
            {
                auto tx = ep.complete();
                if (not tx.has_value())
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
                for (auto b : *tx)
                {
                    if (b != static_cast<uint8_t>(received))
                    {
                        corrupted = true;
                        return;
                    }
                    ++received;
                }
                auto next = buf.advance(*tx, (tx->size() % MPS) == 0);
                if (next.has_value() and not ep.send(*next))
                {
                    ++rejected_sends;
                    buf.cancel_consume(*next);
                }
            }
        }};

        std::array<uint8_t, 5> chunk{};
        for (size_t sent = 0; sent < TOTAL;)
        {
            const size_t length = std::min(chunk.size(), TOTAL - sent);
            for (size_t i = 0; i < length; ++i)
            {
                chunk[i] = static_cast<uint8_t>(sent + i);
            }
            size_t written = length;
            if (auto tx = buf.write(chunk.data(), &written); tx.has_value() and not ep.send(*tx))
            {
                ++rejected_sends;
                buf.cancel_consume(*tx);
            }
            sent += written;
            if (written < length)
            {
                if (stalled or corrupted)
                {
                    break;
                }
                std::this_thread::yield();
                // the rest of the chunk is regenerated from the new position
            }
        }
        consumer.join();

        CHECK(not stalled.load());
        CHECK(not corrupted.load());
        CHECK(rejected_sends.load() == 0U);
    };
};

SUITE(serial_rx_buffer)
{
    TEST_CASE("a side in flight is not offered again")
    {
        rx_fixture f;
        auto a = f.buf.empty_side();
        CHECK(a.data() == f.side(0));
        CHECK(a.size() == SIDE);

        // side 0 completed, but its data isn't published yet: only side 1 may be armed
        auto b = f.buf.empty_side();
        CHECK(b.data() == f.side(1));
        CHECK(f.buf.empty_side().empty());

        // side 1 is still armed, so it isn't armed again from the completion
        CHECK(not f.buf.set_produced(f.receive(a, 3)));
        CHECK(f.buf.empty_side().empty());
    };

    TEST_CASE("an armed side reads as empty")
    {
        rx_fixture f;
        [[maybe_unused]] auto a = f.buf.empty_side();
        std::array<uint8_t, 2 * SIDE> out{};
        CHECK(f.buf.read(out.data(), out.size()) == 0U);
        [[maybe_unused]] auto b = f.buf.empty_side();
        CHECK(f.buf.read(out.data(), out.size()) == 0U);
    };

    TEST_CASE("received data is read in order, and frees its side")
    {
        rx_fixture f;
        auto a = f.buf.empty_side();
        CHECK(f.buf.set_produced(f.receive(a, 3)));
        auto b = f.buf.empty_side();
        CHECK(b.data() == f.side(1));
        CHECK(not f.buf.set_produced(f.receive(b, 2)));
        CHECK(f.buf.empty_side().empty());

        std::array<uint8_t, 2 * SIDE> out{};
        CHECK(f.buf.read(out.data(), 2) == 2U);
        CHECK(out[0] == 1);
        CHECK(out[1] == 2);
        CHECK(f.buf.read(out.data(), out.size()) == 1U);
        CHECK(out[0] == 3);

        // side 0 is read out, it can be armed again while side 1 is read
        auto c = f.buf.empty_side();
        CHECK(c.data() == f.side(0));
        CHECK(f.buf.read(out.data(), out.size()) == 2U);
        CHECK(out[0] == 4);
        CHECK(out[1] == 5);
        CHECK(f.buf.read(out.data(), out.size()) == 0U);
    };

    TEST_CASE("release frees a side whose transfer couldn't start")
    {
        rx_fixture f;
        auto a = f.buf.empty_side();
        auto b = f.buf.empty_side();
        f.buf.release(b);
        CHECK(f.buf.empty_side().data() == f.side(1));
        f.buf.release(a);
        CHECK(f.buf.empty_side().data() == f.side(0));
    };

    TEST_CASE("release_armed frees the armed sides, and keeps the received data")
    {
        rx_fixture f;
        auto a = f.buf.empty_side();
        CHECK(f.buf.set_produced(f.receive(a, 3)));
        [[maybe_unused]] auto b = f.buf.empty_side();

        // the endpoint is closed, the completion of side 1 never comes
        f.buf.release_armed();
        CHECK(f.buf.empty_side().data() == f.side(1));

        std::array<uint8_t, 2 * SIDE> out{};
        CHECK(f.buf.read(out.data(), out.size()) == 3U);
        CHECK(out[0] == 1);
    };

    TEST_CASE("an empty completion frees its side")
    {
        rx_fixture f;
        auto a = f.buf.empty_side();
        CHECK(f.buf.set_produced(f.receive(a, 0)));
        CHECK(f.buf.empty_side().data() == f.side(0));
    };

    TEST_CASE("discard drops the received data, and keeps the armed side armed")
    {
        rx_fixture f;
        auto a = f.buf.empty_side();
        f.buf.set_produced(f.receive(a, 3));
        auto b = f.buf.empty_side();
        CHECK(b.data() == f.side(1));
        f.buf.discard();

        std::array<uint8_t, 2 * SIDE> out{};
        CHECK(f.buf.read(out.data(), out.size()) == 0U);
        // side 1 is still in flight, only side 0 is free
        CHECK(f.buf.empty_side().data() == f.side(0));
        CHECK(f.buf.empty_side().empty());

        // the transfer in flight completes into the still armed side
        f.buf.set_produced(f.receive(b, 2));
        CHECK(f.buf.read(out.data(), out.size()) == 2U);
        CHECK(out[0] == 4);
    };
};
