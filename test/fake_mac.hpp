// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "usb/control.hpp"
#include "usb/df/ep_flags.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
#include "usb/standard/descriptors.hpp"

namespace test
{
inline std::string hex(uint8_t value)
{
    constexpr std::array<char, 16> digits{'0', '1', '2', '3', '4', '5', '6', '7',
                                          '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    return {digits[value >> 4U], digits[value & 0xfU]};
}

/// @brief  A port that holds the enqueued transfers until the test completes them, and reports
///         their cancellations synchronously, as the MCUX port does (or late, when told to, as
///         Zephyr's MCUX UDC drivers do). The pending transfers are guarded by a mutex, so the
///         test may complete them from another thread; the reports are made outside of it, as
///         the completion may submit the next transfer.
class fake_mac : public usb::df::mac
{
  public:
    using address = usb::endpoint::address;
    using transfer = usb::df::transfer;
    using ep_desc = usb::standard::descriptor::endpoint;

    struct pending
    {
        address addr;
        transfer xfer;
    };

    /// @brief  Completes the oldest pending transfer of the endpoint.
    /// @param  size: the transferred size, by default the whole transfer
    bool complete(address addr, std::optional<uint16_t> size = std::nullopt,
                  transfer::outcome outcome = transfer::outcome::SUCCESS)
    {
        auto p = take_pending(addr);
        if (not p.has_value())
        {
            return false;
        }
        ep_transfer_complete(addr, transfer(p->xfer.data(), size.value_or(p->xfer.size()), outcome,
                                            p->xfer.endpoint()));
        return true;
    }
    [[nodiscard]] size_t pending_count(address addr) const
    {
        const std::scoped_lock lock{mutex_};
        return static_cast<size_t>(
            std::ranges::count_if(pending_, [addr](const pending& p) { return p.addr == addr; }));
    }
    /// @return the oldest pending transfer of the endpoint, without taking it
    [[nodiscard]] std::optional<transfer> peek(address addr) const
    {
        const std::scoped_lock lock{mutex_};
        auto it =
            std::ranges::find_if(pending_, [addr](const pending& p) { return p.addr == addr; });
        if (it == pending_.end())
        {
            return std::nullopt;
        }
        return it->xfer;
    }
    /// @brief  Takes the oldest pending transfer of the endpoint without reporting it, to report
    ///         it later, e.g. after a configuration change.
    transfer take(address addr) { return take_pending(addr).value().xfer; }
    void report(address addr, const transfer& t) { ep_transfer_complete(addr, t); }
    void drop(address addr, const transfer& t = {}) { ep_transfer_dropped(addr, t); }
    [[nodiscard]] bool claimed(address addr) const { return ep_is_claimed(addr); }
    /// @brief  The port processes a SOF in the USB dispatch context.
    void sof_event(uint32_t ticks = 0) { sof_trigger(ticks); }
    /// @brief  The host resets the bus.
    void reset() { bus_reset(); }
    /// @brief  The host makes a control transfer.
    /// @param  data: the data stage of a control write
    /// @return the data of the reply (empty if there is none), or nothing if it's stalled
    std::optional<std::vector<uint8_t>> control(const usb::control::request& req,
                                                const std::vector<uint8_t>& data = {})
    {
        request() = req;
        const auto reply = control_ep_setup();
        if (reply.stalled())
        {
            return std::nullopt;
        }
        std::vector<uint8_t> result;
        if (req.wLength > 0)
        {
            if (req.direction() == usb::direction::IN)
            {
                result.assign(reply.data(), reply.data() + reply.size());
            }
            else
            {
                std::ranges::copy(data, reply.data());
                if (not control_ep_data(usb::direction::OUT,
                                        transfer(reply.data(), static_cast<uint16_t>(data.size()))))
                {
                    return std::nullopt;
                }
            }
        }
        control_ep_status();
        return result;
    }
    [[nodiscard]] bool ep_is_stalled(usb::df::ep_handle eph) const override
    {
        return halted_.test(ep_handle_to_address(eph));
    }
    /// @return the transfers whose cancellation was held back (see @ref late_cancellations)
    std::vector<pending> take_late()
    {
        const std::scoped_lock lock{mutex_};
        return std::exchange(late_, {});
    }

    // NOLINTBEGIN(*-non-private-member-variables-in-classes)
    std::vector<ep_desc> enabled_;
    /// @brief  Called with a description of each port call.
    std::function<void(const std::string&)> log;
    /// @brief  The result of the next enqueues, ok to accept them.
    usb::result enqueue_result{usb::result::ok};
    /// @brief  The result of the next halt changes, ok to apply them.
    usb::result halt_result{usb::result::ok};
    /// @brief  The number of halt changes that reached the port, including the failed ones.
    unsigned halt_calls{};
    /// @brief  Called in the enqueue, after the transfer is pending (or rejected), e.g. to inject
    ///         a completion or a close right there.
    std::function<void(address)> on_enqueue;
    /// @brief  The cancellations of a disable or a dequeue aren't reported, but kept for
    ///         @ref take_late(), as a driver that reports them late.
    bool late_cancellations{};
    // NOLINTEND(*-non-private-member-variables-in-classes)

  private:
    void record(const std::string& text) const
    {
        if (log)
        {
            log(text);
        }
    }
    std::optional<pending> take_pending(address addr)
    {
        const std::scoped_lock lock{mutex_};
        auto it =
            std::ranges::find_if(pending_, [addr](const pending& p) { return p.addr == addr; });
        if (it == pending_.end())
        {
            return std::nullopt;
        }
        auto p = *it;
        pending_.erase(it);
        return p;
    }

    bool ep_enable(const ep_desc& desc) override
    {
        record("enable " + hex(desc.address()));
        enabled_.push_back(desc);
        halted_.clear(desc.address());
        return true;
    }
    usb::result ep_disable(address addr) override
    {
        record("disable " + hex(addr));
        cancel(addr);
        return usb::result::ok;
    }
    usb::result ep_enqueue(const transfer& xfer) override
    {
        auto addr = ep_handle_to_address(xfer.endpoint());
        record("enqueue " + hex(addr));
        auto res = enqueue_result;
        if (res == usb::result::ok)
        {
            const std::scoped_lock lock{mutex_};
            pending_.push_back({addr, xfer});
        }
        if (on_enqueue)
        {
            on_enqueue(addr);
        }
        return res;
    }
    usb::result ep_dequeue(address addr) override
    {
        cancel(addr);
        return usb::result::ok;
    }
    usb::result ep_halt(address addr, bool stall) override
    {
        halt_calls++;
        if (halt_result != usb::result::ok)
        {
            return halt_result;
        }
        if (stall and ep_is_claimed(addr))
        {
            record("halt dequeue " + hex(addr));
            cancel(addr);
        }
        if (stall)
        {
            halted_.test_and_set(addr);
        }
        else
        {
            halted_.clear(addr);
        }
        return usb::result::ok;
    }
    void cancel(address addr)
    {
        while (auto p = take_pending(addr))
        {
            if (late_cancellations)
            {
                const std::scoped_lock lock{mutex_};
                late_.push_back(*p);
                continue;
            }
            ep_transfer_complete(addr, transfer(p->xfer.data(), 0, transfer::outcome::CANCELLED,
                                                p->xfer.endpoint()));
        }
    }

    mutable std::mutex mutex_;
    std::vector<pending> pending_;
    std::vector<pending> late_;
    usb::df::ep_flags halted_;
};

} // namespace test
