// SPDX-License-Identifier: MPL-2.0
#include "usb/df/vendor/lwip/ncm_netif.hpp"
#include <algorithm>
#include <lwip/debug.h>
#include <lwip/etharp.h>
#include <lwip/netifapi.h>
#include <netif/ethernet.h>
#include <optional>
#include <tuple>

using namespace freertos;
using namespace std::chrono_literals;

namespace usb::df::lwip
{
ncm_netif::ncm_netif(const usb::cdc::mac_address& local_address, freertos::thread* worker_thread)
    : notifier_{*worker_thread}
{
    netif_.hwaddr_len = sizeof(local_address);
    std::memcpy(netif_.hwaddr, local_address.data(), sizeof(local_address));
}

err_t ncm_netif::init(::netif* netif)
{
    assert(&static_cast<ncm_netif*>(netif->state)->netif_ == netif);

    netif->name[0] = 'u';
    netif->name[1] = 'n';
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST;
#if LWIP_IPV4 && LWIP_ARP
    netif->flags |= NETIF_FLAG_ETHARP;
    netif->output = etharp_output;
#endif
#if LWIP_IPV6
    netif->output_ip6 = ethip6_output;
#if LWIP_IPV6_MLD
    netif->flags |= NETIF_FLAG_MLD6;
#endif
#endif
    netif->linkoutput = link_output;

    // notify the network interface of status changes,
    // so the NCM connection state can follow it
#if LWIP_NETIF_STATUS_CALLBACK
    netif_set_status_callback(
        netif, [](::netif* netif)
        { static_cast<ncm_netif*>(netif->state)->notify_worker(STATE_CHANGE_FLAG); });
#endif

    return ERR_OK;
}

c2usb::result ncm_netif::allocate_datagram(cdc::ncm::function& function, size_t size,
                                           std::span<uint8_t>& datagram)
{
    auto result = function.allocate_datagram(size, datagram);
    if (result != std::errc::resource_unavailable_try_again)
    {
        return result;
    }
    if (tx_stalled_.load())
    {
        // sent before the worker set the link down
        return std::errc::network_down;
    }

    constexpr std::chrono::milliseconds timeout{CONFIG_C2USB_LWIP_NCM_NETIF_TX_TIMEOUT_MS};
    const auto deadline = tick_timer::now() + freertos::detail::to_tick_duration(timeout);
    bool signaled{};
    do
    {
        // wait for the TX buffer to become available, or for a state change
        // (the signal may be an earlier one, that this thread didn't need to wait for)
        tick_timer::duration wait_time{freertos::forever};
        if (timeout > 0ms)
        {
            wait_time = duration_until(deadline);
        }
        signaled = this_thread::wait_signal_for(wait_time);
        if (not signaled)
        {
            // set before the last try, so a completion either gives it space, or clears this
            tx_stalled_.store(true);
        }
        result = function.allocate_datagram(size, datagram);
    } while (signaled and (result == std::errc::resource_unavailable_try_again));

    if (result != std::errc::resource_unavailable_try_again)
    {
        clear_tx_stall();
    }
    else
    {
        LWIP_DEBUGF(NETIF_DEBUG, ("ncm_netif: Host isn't reading, setting the link down\n"));
        // the completion of the pending transfer sets it up again
        notify_worker(STATE_CHANGE_FLAG);
        result = std::errc::network_down;
    }
    if (thread::get_current() == notifier_.get_thread())
    {
        // lwIP also sends from the worker, when the link is set up:
        // the wait took the notification of the worker's flags, but left the flags
        notifier_.signal();
    }
    return result;
}

void ncm_netif::clear_tx_stall()
{
    if (tx_stalled_.load() and tx_stalled_.exchange(false))
    {
        LWIP_DEBUGF(NETIF_DEBUG, ("ncm_netif: Host is reading again\n"));
        notify_worker(STATE_CHANGE_FLAG);
    }
}

err_t ncm_netif::link_output(::netif* netif, ::pbuf* packet)
{
    auto& self = *static_cast<ncm_netif*>(netif->state);
    auto* function = self.function_.load();
    if (!function)
    {
        return ERR_RTE;
    }

    // only one thread is allowed to transmit at a time, ensured by lwip core lock
    [[maybe_unused]] auto other = self.tx_thread_.exchange(thread::get_current());
    assert(other == nullptr);

    std::span<uint8_t> datagram;
    const auto result = self.allocate_datagram(*function, packet->tot_len, datagram);
    self.tx_thread_.store(nullptr);

    if (result == std::errc::not_connected)
    {
        return ERR_RTE;
    }
    if (result != c2usb::result::ok)
    {
        return ERR_IF;
    }

    // when allocated, insert the packet data into the datagram
    if (pbuf_copy_partial(packet, datagram.data(), packet->tot_len, 0) != packet->tot_len)
    {
        function->discard_datagram();
        return ERR_BUF;
    }
    // commit the datagram for transmission
    return function->commit_datagram(datagram) == c2usb::result::ok ? ERR_OK : ERR_IF;
}

void ncm_netif::worker()
{
    // direct to task notifications are used, the thread must match what's being notified
    assert(thread::get_current() == notifier_.get_thread());

    thread::notify_value event_flags{};
    tick_timer::duration timeout{freertos::forever};
    // when to retry the failed transfers, see transfer_retry_needed()
    std::optional<tick_timer::time_point> retry_time;
    while (true)
    {
        // the retry flags set below are kept: the wait overwrites its output even on timeout
        thread::notify_value received_flags{};
        const auto wait_time =
            retry_time ? std::min(timeout, tick_timer::duration(duration_until(*retry_time)))
                       : timeout;
        if (this_thread::wait_notification_for(wait_time, &received_flags, 0, ~0U))
        {
            event_flags |= received_flags;
        }
        if (event_flags & TERMINATE_FLAG)
        {
            return;
        }
        // other events are sent by the function callbacks, so function must be valid
        auto& function = *function_.load();
        assert(&function != nullptr);

        // when all goes well, only need to wait for the next event
        timeout = freertos::forever;

        if (event_flags & RETRY_FLAG)
        {
            event_flags &= ~RETRY_FLAG;

            // after a short delay, so a persistent failure doesn't keep the worker busy
            if (not retry_time)
            {
                retry_time = tick_timer::now() + tick_timer::duration(10ms);
            }
        }
        if (retry_time and (duration_until(*retry_time) == tick_timer::duration::zero()))
        {
            retry_time.reset();
            function.retry_transfers();
        }
        if (event_flags & STATE_CHANGE_FLAG)
        {
            event_flags &= ~STATE_CHANGE_FLAG;

            switch (function.get_state())
            {
            case cdc::ncm::state::CONNECTED:
                if (tx_stalled_.load())
                {
                    netifapi_netif_set_link_down(&netif_);
                }
                else
                {
                    netifapi_netif_set_link_up(&netif_);
                }
                if (netif_is_up(&netif_))
                {
                    break;
                }
                if (auto result = function.disconnect(); result != c2usb::result::ok)
                {
                    LWIP_DEBUGF(NETIF_DEBUG,
                                ("ncm_netif: Failed to disconnect: %d\n", result.to_int()));
                    timeout = 50ms;
                    event_flags |= STATE_CHANGE_FLAG;
                }
                break;
            case cdc::ncm::state::ENABLED:
                netifapi_netif_set_link_down(&netif_);
                if (not netif_is_up(&netif_))
                {
                    break;
                }
                if (auto result = function.connect(); result != c2usb::result::ok)
                {
                    LWIP_DEBUGF(NETIF_DEBUG,
                                ("ncm_netif: Failed to connect: %d\n", result.to_int()));
                    timeout = 50ms;
                    event_flags |= STATE_CHANGE_FLAG;
                }
                break;
            case cdc::ncm::state::DISABLED:
            default:
                netifapi_netif_set_link_down(&netif_);
                break;
            }
        }
        if (event_flags & DATA_RECEIVED_FLAG)
        {
            event_flags &= ~DATA_RECEIVED_FLAG;

            // each datagram is only consumed once the network stack accepted it,
            // the retry peeks the same one again (unless the link was reset meanwhile)
            for (auto rx_dg = function.peek_datagram(); not rx_dg.empty();
                 rx_dg = function.peek_datagram())
            {
                // allocate packet, insert data and pass it to the network interface
                auto* packet = pbuf_alloc(PBUF_RAW, rx_dg.size(), PBUF_POOL);
                if ((packet == nullptr) or
                    (pbuf_take(packet, rx_dg.data(), rx_dg.size()) != ERR_OK) or
                    (netif_.input(packet, &netif_) != ERR_OK))
                {
                    LWIP_DEBUGF(NETIF_DEBUG, ("ncm_netif: Failed to pass rx datagram\n"));
                    if (packet)
                    {
                        pbuf_free(packet);
                    }
                    // retry after a short delay
                    timeout = 10ms;
                    event_flags |= DATA_RECEIVED_FLAG;
                    break;
                }
                function.consume_datagram();
            }
        }
    }
}

void ncm_netif::state_change(cdc::ncm::function& function,
                             [[maybe_unused]] cdc::ncm::state old_state,
                             [[maybe_unused]] cdc::ncm::state new_state)
{
    // this will always be the first callback, store the function pointer
    function_.store(&function);
    notify_worker(STATE_CHANGE_FLAG);

    // unblock waiting TX thread
    tx_buffer_available(function);
}

void ncm_netif::data_received([[maybe_unused]] cdc::ncm::function& function)
{
    notify_worker(DATA_RECEIVED_FLAG);
}

void ncm_netif::transfer_retry_needed([[maybe_unused]] cdc::ncm::function& function)
{
    notify_worker(RETRY_FLAG);
}

void ncm_netif::tx_buffer_available([[maybe_unused]] cdc::ncm::function& function)
{
    if (auto* tx_thread = tx_thread_.load(); tx_thread != nullptr)
    {
        thread::notifier notifier{*tx_thread};
        notifier.signal();
    }
    clear_tx_stall();
}

} // namespace usb::df::lwip
