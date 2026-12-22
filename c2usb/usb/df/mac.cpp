// SPDX-License-Identifier: MPL-2.0
#include "usb/df/mac.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <utility>
#include "c2usb.hpp"
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/device.hpp"
#include "usb/df/function.hpp"
#include "usb/df/stream/base.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
#include "usb/speeds.hpp"
#include "usb/standard/descriptors.hpp"
#include "usb/standard/requests.hpp"

namespace usb::df
{
void mac::init(device& dev_if, const usb::speeds& speeds)
{
    dev_if_ = &dev_if;
    init(speeds);
}

void mac::deinit([[maybe_unused]] device& dev_if)
{
    assert(&dev_if == dev_if_);
    stop();
    deinit();
    dev_if_ = nullptr;
}

void mac::start()
{
#ifndef NDEBUG
    [[maybe_unused]] const bool overlapping = transitioning_.exchange(true);
    assert(not overlapping and "start() and stop() must not be called concurrently");
#endif
    // the intent is published first, so that a VBUS event processed meanwhile attaches
    if (not active_.exchange(true))
    {
        set_attached(true);
    }
#ifndef NDEBUG
    transitioning_.store(false);
#endif
}

void mac::stop()
{
#ifndef NDEBUG
    [[maybe_unused]] const bool overlapping = transitioning_.exchange(true);
    assert(not overlapping and "start() and stop() must not be called concurrently");
#endif
    // the intent is published first, so that a VBUS event processed meanwhile doesn't attach
    if (active_.exchange(false))
    {
        set_attached(false);
        // the host forgets the device on detach, a new connection starts without remote wakeup
        set_remote_wakeup(false);
    }
#ifndef NDEBUG
    transitioning_.store(false);
#endif
}

void mac::detached()
{
    control_ep_end(false);
    assert(dev_if_ != nullptr);
    dev_if_->on_detach();
}

void mac::bus_reset()
{
    control_ep_end(false);
    set_remote_wakeup(false);
    bool power_change = power_state() != power::state::L0_ON;
    power_state_.store(power::state::L0_ON);
    assert(dev_if_ != nullptr);
    dev_if_->on_bus_reset(power_change ? device::event::POWER_STATE_CHANGE : device::event::NONE);
    allocate_endpoints();
}

void mac::set_power_state(power::state new_state)
{
    if (new_state == power_state())
    {
        return;
    }
    if (new_state == power::state::L3_OFF)
    {
        control_ep_end(false);
        // the host forgets the device on power loss, as on detach
        set_remote_wakeup(false);
    }
    power_state_.store(new_state);
    assert(dev_if_ != nullptr);
    dev_if_->on_power_state_change(new_state);
}

uint32_t mac::granted_bus_current_uA() const
{
    switch (power_state())
    {
    case power::state::L3_OFF:
        return 0;
    case power::state::L2_SUSPEND:
        return 2'500;
    default:
        if (configured())
        {
            return active_config().info().max_power_mA() * 1'000;
        }
        return 100'000;
    }
}

void mac::set_config(config::view config)
{
    // invalidate the handles of the previous configuration, before any endpoint is opened
    ep_generation_.store(static_cast<uint8_t>(
        (static_cast<unsigned>(ep_generation_.load()) + EP_HANDLE_GENERATION_STEP) &
        EP_HANDLE_GENERATION_MASK));
    const bool notify_sof = std::ranges::any_of(
        config.interfaces(), [](const config::interface& iface) { return iface.sof_notify(); });
    allocate_endpoints(config.active_endpoints(), notify_sof);
    // publish after the endpoints are allocated
    active_config_.store(config, std::memory_order_release);
}

usb::result mac::remote_wakeup()
{
    if (!std_status().remote_wakeup)
    {
        return usb::result::operation_not_permitted;
    }
    if (power_state() == power::state::L0_ON)
    {
        return usb::result::already_connected;
    }
    if (power_state() == power::state::L3_OFF)
    {
        return usb::result::not_connected;
    }
    return signal_remote_wakeup();
}

void mac::control_ep_end(bool success)
{
    // taken first, so the transfer ends once, even if the target causes another event
    if (auto* target = std::exchange(ctrl_msg_.target_, nullptr); target != nullptr)
    {
        target->control_complete(ctrl_msg_, success);
    }
}

transfer mac::control_ep_setup()
{
    // a new SETUP ends the previous transfer, whatever stage it was in
    control_ep_end(false);

    if ((request().direction() == direction::OUT) and (request().wLength > 0))
    {
        // a control write is dispatched once its data is received into the control buffer
        // the speed is known during control transfers
        // NOLINTNEXTLINE(clang-analyzer-core.DivideZero)
        const auto mps = control_ep_max_packet_size(speed());
        const size_t rx_size = ((size_t(request().wLength) + mps - 1) / mps) * mps;
        if (rx_size > control_buffer_capacity()) [[unlikely]]
        {
            // too large for the control buffer: a function can't receive it
            return transfer::stall();
        }
        return {ctrl_msg_.buffer_.begin(), static_cast<transfer::size_type>(rx_size)};
    }
    return control_ep_dispatch();
}

const transfer& mac::control_ep_dispatch(buffer::size_type received)
{
    ctrl_msg_.set_pending(received);
    dev_if_->on_control_request(ctrl_msg_);
    assert(ctrl_msg_.replied_ and "the request isn't replied to");
    if (ctrl_msg_.data_.stalled())
    {
        // also when it was registered before the rejection, or without a reply
        ctrl_msg_.target_ = nullptr;
    }
    return ctrl_msg_.data_;
}

bool mac::control_ep_data(direction ep_dir, const transfer& t)
{
    if (not is_control_data_stage(ep_dir))
    {
        return false;
    }
    if (ep_dir == direction::IN)
    {
        return true;
    }
    // the data was received into the control buffer, and at most wLength of it counts
    assert(t.empty() or (t.data() == ctrl_msg_.buffer_.begin()));
    return not control_ep_dispatch(std::min(t.size(), transfer::size_type(request().wLength)))
                   .stalled();
}

ep_handle mac::ep_open(const standard::descriptor::endpoint& desc)
{
    if (not ep_enable(desc))
    {
        return {};
    }
    // Opened last, so that a sender sees the endpoint open only when it is
    const auto addr = desc.address();
    open_flags_.test_and_set(addr);
    return ep_address_to_handle(addr);
}

result mac::ep_close(ep_handle& eph)
{
    auto addr = ep_handle_to_address(eph);
    if (not open_flags_.test(addr))
    {
        // called again from the cancellation callback
        return result::ok;
    }
    // No new transfer can be started from here on, not even in the cancellation callbacks
    open_flags_.clear(addr);
    // The cancellations are delivered while the handle is still valid.
    // A streamed endpoint's go to its stream, still attached.
    auto res = ep_disable(addr);
    eph = {};
    return res;
}

result mac::ep_transfer(const transfer& xfer, [[maybe_unused]] direction dir)
{
    auto addr = ep_handle_to_address(xfer.endpoint());
    assert(addr.direction() == dir);
    // Claim first, then check that the endpoint is open (see ep_submit()).
    if (busy_flags_.test_and_set(addr))
    {
        return result::device_or_resource_busy;
    }
    auto res = ep_submit(xfer, false);
    if (res != result::ok)
    {
        busy_flags_.clear(addr);
    }
    return res;
}

result mac::ep_submit(const transfer& xfer, bool streamed)
{
    // The checks and the enqueue must not interleave with an endpoint close or a configuration
    // change, where those run in an ISR.
    auto addr = ep_handle_to_address(xfer.endpoint());
    return in_atomic_section(
        [&]() -> result
        {
            if (not open_flags_.test(addr) or not ep_handle_current(xfer.endpoint()))
            {
                // the endpoint is closed or closing (e.g. called from its cancellation callback),
                // or the handle belongs to a previous configuration
                return result::connection_reset;
            }
            if (ep_address_to_config(addr).is_stream() != streamed) [[unlikely]]
            {
                // a direct transfer on a streamed endpoint (its stream is its only user),
                // or a stream's on an endpoint that isn't streamed
                return result::operation_not_permitted;
            }
            return ep_enqueue(xfer);
        });
}

result mac::ep_cancel(ep_handle eph)
{
    // The generation check and the cancellation must not interleave with a configuration
    // change, where that runs in an ISR.
    return in_atomic_section(
        [&]() -> result
        {
            if (not ep_handle_current(eph))
            {
                // the handle belongs to a previous configuration, its endpoint may be reopened
                return result::connection_reset;
            }
            return ep_dequeue(ep_handle_to_address(eph));
        });
}

result mac::ep_change_stall(ep_handle eph, bool stall)
{
    // as in ep_cancel(): stalling cancels the pending transfer
    return in_atomic_section(
        [&]() -> result
        {
            if (not ep_handle_current(eph))
            {
                // the handle belongs to a previous configuration, its endpoint may be reopened
                return result::connection_reset;
            }
            return ep_halt(ep_handle_to_address(eph), stall);
        });
}

void mac::ep_transfer_complete(endpoint::address addr, const transfer& t)
{
    if (not ep_handle_current(t.endpoint())) [[unlikely]]
    {
        // submitted with the handle of a previous configuration, after the endpoint was closed
        return ep_transfer_dropped(addr, t);
    }
    assert(configured());
    const auto& ep = ep_address_to_config(addr);
    if (auto* const stream = ep.stream()) [[unlikely]]
    {
        // a stream's transfer holds no busy claim, and the stream matches it to its submission
        return stream->complete(t);
    }
    // End the claim before the callback, which may submit the next transfer.
    busy_flags_.clear(addr);
    if (ep.valid())
    {
        ep.interface().function().ep_callback(t);
    }
}

void mac::ep_transfer_dropped(endpoint::address addr, const transfer& t)
{
    const auto& ep = ep_address_to_config(addr);
    auto* const stream = ep.stream();
    if (stream and t.endpoint().valid() and ep_handle_current(t.endpoint())) [[unlikely]]
    {
        // reported after the close: the stream doesn't reuse the transfer's buffer before this
        return stream->complete(transfer(t.data(), 0, transfer::outcome::CANCELLED, t.endpoint()));
    }
    // The element of the active configuration tells whether the transfer held the busy claim.
    // For the transfer of a previous configuration that's a guess: it's wrong if the endpoint
    // changed between streamed and direct across the configurations (a direct transfer's
    // claim is then kept, or a stream's transfer releases a direct sender's claim).
    if (not stream)
    {
        busy_flags_.clear(addr);
    }
}

bool mac::ep_is_claimed(endpoint::address addr) const
{
    if (auto* const stream = ep_address_to_config(addr).stream()) [[unlikely]]
    {
        return stream->in_flight();
    }
    return busy_flags_.test(addr);
}

void mac::sof_trigger() const
{
    // it is only correct to deliver SOF notifications if the device is configured and the function
    // has requested them, however this call is no-op if not configured
    // assert(configured());
    const auto config = active_config();
    for (const auto& iface : config.interfaces())
    {
        if (iface.sof_notify())
        {
            iface.function().sof_callback(iface);
        }
    }
}

bool mac::is_set_address_message() const
{
    using namespace usb::standard::device;
    return (request() == SET_ADDRESS);
}

bool mac::is_test_mode_message() const
{
    using namespace usb::standard::device;
    return (request() == SET_FEATURE) and (request().wValue == feature::TEST_MODE);
}

const config::endpoint& mac::ep_address_to_config(endpoint::address addr) const
{
    const auto config = active_config();
    return config.endpoints().at(addr);
}

ep_handle mac::ep_address_to_handle(endpoint::address addr) const
{
    if ((addr.number() == 0) or not configured())
    {
        return {};
    }
    return ep_handle(static_cast<uint8_t>(
        static_cast<unsigned>(ep_generation_.load()) |
        (static_cast<unsigned>(static_cast<uint8_t>(addr)) & EP_HANDLE_ADDRESS_MASK)));
}

} // namespace usb::df
