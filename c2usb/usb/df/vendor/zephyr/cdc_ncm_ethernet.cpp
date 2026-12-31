// SPDX-License-Identifier: MPL-2.0
#include "usb/df/vendor/zephyr/cdc_ncm_ethernet.hpp"
#include <atomic>
#include <cerrno>
#include <chrono> // NOLINT(misc-include-cleaner): std::chrono_literals
#include <cstdint>
#include <span>
#include <utility>
#include "c2usb.hpp"
#include "usb/df/class/cdc_ncm.hpp"
#include <magic_enum/magic_enum.hpp>
#include <system_error>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_pkt.h>

// Zephyr logging macro
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables,misc-use-internal-linkage)
LOG_MODULE_REGISTER(cdc_ncm_eth, CONFIG_C2USB_CDC_NCM_ETHERNET_LOG_LEVEL);

extern "C" int c2usb_cdc_ncm_ethernet_init(const ::device* dev)
{
    new (dev->data) usb::df::zephyr::cdc_ncm_ethernet(dev);
    return 0;
}

extern "C" void c2usb_cdc_ncm_ethernet_get_mac(const ::device* dev, uint8_t* mac_address)
    __attribute__((weak));

namespace usb::df::zephyr
{
using namespace std::chrono_literals;

#if CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_MS > 0
// Shared by all devices. It only runs when the application and the network stack have nothing to
// do, so no datagram is about to follow the held ones. Above the lowest priority, which may be used
// by threads that never sleep.
static constexpr int FLUSH_PRIORITY = K_LOWEST_APPLICATION_THREAD_PRIO - 1;
static K_KERNEL_STACK_DEFINE(flush_stack, CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_STACK_SIZE);
static ::k_work_q flush_queue;
#endif

cdc_ncm_ethernet::cdc_ncm_ethernet(const ::device* dev)
    : ::c2usb_cdc_ncm_ethernet{}
{
    config_ = static_cast<const ::c2usb_cdc_ncm_ethernet_config*>(dev->config);
    ::k_work_init_delayable(&works_, &perform_work_handler);
    work_queue_ = &::k_sys_work_q;
    ::k_event_init(&events_);
#if CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_MS > 0
    ::k_work_init(
        &idle_flush_,
        [](::k_work* work)
        {
            flush(CONTAINER_OF(work, c2usb_cdc_ncm_ethernet_driver_data, driver_data.idle_flush_));
        });
    ::k_work_init_delayable(&timed_flush_,
                            [](::k_work* work)
                            {
                                flush(CONTAINER_OF(work, c2usb_cdc_ncm_ethernet_driver_data,
                                                   driver_data.timed_flush_.work));
                            });
    if (static bool started; not std::exchange(started, true))
    {
        static constexpr ::k_work_queue_config config{.name = "ncm_flush"};
        ::k_work_queue_start(&flush_queue, flush_stack, K_KERNEL_STACK_SIZEOF(flush_stack),
                             FLUSH_PRIORITY, &config);
    }
#endif
}

#if CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_MS > 0
void cdc_ncm_ethernet::flush(c2usb_cdc_ncm_ethernet_driver_data* data)
{
    if (auto* function = std::atomic_ref(data->driver_data.function_).load())
    {
        function->flush();
    }
}
#endif

cdc_ncm_ethernet* cdc_ncm_ethernet::from_device(const ::device* dev)
{
    if ((dev == nullptr) or (dev->data == nullptr) or not device_is_ready(dev))
    {
        return nullptr;
    }
    return static_cast<cdc_ncm_ethernet*>(const_cast<void*>(dev->data));
}

void cdc_ncm_ethernet::destruct(cdc::ncm::function& function)
{
    // the function's network interface
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    auto& self = static_cast<cdc_ncm_ethernet&>(function.get_network_interface());
    // the work started from now on finds no function, wait for the one in progress
    std::atomic_ref(self.function_).store(nullptr);
    ::k_work_sync sync{};
    ::k_work_cancel_delayable_sync(&self.works_, &sync);
#if CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_MS > 0
    ::k_work_cancel_delayable_sync(&self.timed_flush_, &sync);
    ::k_work_cancel_sync(&self.idle_flush_, &sync);
#endif
    ::net_if_carrier_off(self.netif_);
    // wake up a sender waiting for TX buffer space
    self.events_handle().set(NEW_STATE_FLAG);

    function.cleanup();
    // qualified: it was constructed here, as this type
    function.function::~function();
}

void cdc_ncm_ethernet::driver_iface_init(::net_if* netif)
{
    auto& self = by_device(::net_if_get_device(netif));
    self.netif_ = netif;

    // retrieve the MAC address from the weakly defined function, if available
    if (auto get_mac = &c2usb_cdc_ncm_ethernet_get_mac)
    {
        get_mac(::net_if_get_device(netif), self.mac_address);
    }
    if (::sys_get_le48(self.mac_address) == 0)
    {
        // generate random MAC address (locally administered, unicast (LAA))
        self.mac_address[0] |= 0x02;
        ::sys_rand_get(&self.mac_address[3], 3);
    }

    ::ethernet_init(netif);
    ::net_if_set_link_addr(netif, self.mac_address, sizeof(self.mac_address), NET_LINK_ETHERNET);
    ::net_if_carrier_off(netif);

    LOG_DBG("network interface initialized");
}

void cdc_ncm_ethernet::state_change([[maybe_unused]] cdc::ncm::function& function,
                                    [[maybe_unused]] cdc::ncm::state old_state,
                                    cdc::ncm::state new_state)
{
    // magic_enum names are null-terminated
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
    LOG_DBG("USB interface %s", magic_enum::enum_name(new_state).data());
    ::atomic_set(&tx_stalled_, 0);
    events_handle().set(NEW_STATE_FLAG);
    if (new_state == cdc::ncm::state::DISABLED)
    {
        ::net_if_carrier_off(netif_);
        work_handle().cancel();
    }
    else
    {
        // the work updates the carrier, even if there's no notification to send;
        // the delay is for repeating a failed one
        const bool in_sync =
            ::net_if_is_admin_up(netif_) == (new_state == cdc::ncm::state::CONNECTED);
        work_handle().reschedule(*work_queue_, in_sync ? 0ms : 10ms);
    }
}

int cdc_ncm_ethernet::driver_start(const ::device* dev)
{
    auto& self = by_device(dev);
    LOG_DBG("network interface started");
    if ((self.function_ != nullptr) and (self.function_->get_state() == cdc::ncm::state::ENABLED))
    {
        self.work_handle().reschedule(*self.work_queue_, 0ms);
    }
    return 0;
}

int cdc_ncm_ethernet::driver_stop(const ::device* dev)
{
    auto& self = by_device(dev);
    LOG_DBG("network interface stopped");
    if ((self.function_ != nullptr) and (self.function_->get_state() == cdc::ncm::state::CONNECTED))
    {
        self.work_handle().reschedule(*self.work_queue_, 0ms);
    }
    return 0;
}

void cdc_ncm_ethernet::perform_work()
{
    auto* function = std::atomic_ref(function_).load();
    if (function == nullptr)
    {
        return;
    }

    // see transfer_retry_needed()
    function->retry_transfers();

    // indicate connection state to network stack
    auto state = function->get_state();
    bool connected = state == cdc::ncm::state::CONNECTED;
    if (connected and (::atomic_get(&tx_stalled_) == 0))
    {
        ::net_if_carrier_on(netif_);
    }
    else
    {
        ::net_if_carrier_off(netif_);
    }
    // try to synchronize connection state to network
    if (::net_if_is_admin_up(netif_) != connected)
    {
        c2usb::result result = c2usb::result::ok;
        switch (state)
        {
        case cdc::ncm::state::ENABLED:
            result = function->connect();
            break;
        case cdc::ncm::state::CONNECTED:
            result = function->disconnect();
            break;
        default:
            break;
        }
        // the notification must be delivered, retry if it fails
        if (result != c2usb::result::ok)
        {
            LOG_ERR("Failed to update link state: %d", result.to_int());
            work_handle().reschedule(*work_queue_, 50ms);
        }
    }

    // deliver received datagrams: each is only consumed once the network stack accepted it,
    // the retry peeks the same one again (unless the link was reset meanwhile)
    for (auto rx_dg = function->peek_datagram(); not rx_dg.empty();
         rx_dg = function->peek_datagram())
    {
        // allocate packet, insert data and pass it to the network interface
        auto* packet = ::net_pkt_rx_alloc_with_buffer(netif_, rx_dg.size(), NET_AF_UNSPEC,
                                                      NET_IPPROTO_IP, K_NO_WAIT);
        if (packet == nullptr)
        {
            // The network stack is behind, the host has to wait. By the retry it has freed several
            // packets, waiting here would wake up for each one, and block the work queue.
            work_handle().reschedule(*work_queue_, 1ms);
            break;
        }
        if ((::net_pkt_write(packet, rx_dg.data(), rx_dg.size()) != 0) or
            (::net_recv_data(netif_, packet) < 0))
        {
            LOG_ERR("Failed to pass rx datagram");
            ::net_pkt_unref(packet);
            // retry after a short delay
            work_handle().reschedule(*work_queue_, 10ms);
            break;
        }
        function->consume_datagram();
    }
}

void cdc_ncm_ethernet::data_received([[maybe_unused]] cdc::ncm::function& function)
{
    work_handle().reschedule(*work_queue_, 0ms);
}

void cdc_ncm_ethernet::clear_tx_stall()
{
    if ((::atomic_get(&tx_stalled_) != 0) and (::atomic_set(&tx_stalled_, 0) != 0))
    {
        LOG_INF("Host is reading again");
        work_handle().reschedule(*work_queue_, 0ms);
    }
}

int cdc_ncm_ethernet::driver_send(const ::device* dev, ::net_pkt* packet)
{
    auto& self = by_device(dev);
    if (self.function_ == nullptr)
    {
        LOG_ERR("Failed to send packet: function not initialized");
        return -ENETDOWN;
    }
    auto& function = *self.function_;
    static constexpr auto tx_timeout =
        CONFIG_C2USB_CDC_NCM_ETHERNET_TX_TIMEOUT_MS > 0
            ? ::zephyr::tick_timer::duration(::zephyr::to_ticks(
                  std::chrono::milliseconds(CONFIG_C2USB_CDC_NCM_ETHERNET_TX_TIMEOUT_MS)))
            : ::zephyr::forever;

    const auto length = ::net_pkt_get_len(packet);
    std::span<uint8_t> datagram;

    c2usb::result result = function.allocate_datagram(length, datagram);
    while (result == std::errc::resource_unavailable_try_again)
    {
        if (::atomic_get(&self.tx_stalled_) != 0)
        {
            // queued before the carrier turned off
            return -ENETDOWN;
        }
        // announced and cleared before trying again, so what happens after that isn't missed
        ::atomic_set(&self.sender_waiting_, 1);
        self.events_handle().clear(TX_DONE_FLAG | NEW_STATE_FLAG);
        result = function.allocate_datagram(length, datagram);
        if (result != std::errc::resource_unavailable_try_again)
        {
            break;
        }
        // block until TX completes, or host disables the function
        if (self.events_handle().wait_any_for(TX_DONE_FLAG | NEW_STATE_FLAG, tx_timeout) != 0)
        {
            continue;
        }
        // set before the last try, so a completion either gives it space, or clears this
        ::atomic_set(&self.tx_stalled_, 1);
        result = function.allocate_datagram(length, datagram);
        if (result != std::errc::resource_unavailable_try_again)
        {
            self.clear_tx_stall();
            break;
        }
        ::atomic_set(&self.sender_waiting_, 0);
        LOG_WRN("Host isn't reading, turning the carrier off");
        // the completion of the pending transfer turns it on again
        self.work_handle().reschedule(*self.work_queue_, 0ms);
        return -ENETDOWN;
    }
    if (::atomic_get(&self.sender_waiting_) != 0)
    {
        ::atomic_set(&self.sender_waiting_, 0);
    }
    if (result != c2usb::result::ok)
    {
        LOG_ERR("Failed to allocate TX datagram: %d", result.to_int());
        return result.to_int();
    }

    ::net_pkt_cursor_init(packet);
    if (auto ret = ::net_pkt_read(packet, datagram.data(), datagram.size()); ret != 0)
    {
        function.discard_datagram();
        return ret;
    }

    // not at full speed: the bus is the limit there, sending at once uses it better
    const bool hold = (CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_MS > 0) and function.high_speed();
    result = function.commit_datagram(datagram, hold);
#if CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_MS > 0
    if (function.holding())
    {
        // sent when nothing else runs, or after the time limit: neither restarts if it's pending
        ::k_work_submit_to_queue(&flush_queue, &self.idle_flush_);
        ::k_work_schedule_for_queue(self.work_queue_, &self.timed_flush_,
                                    K_MSEC(CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_MS));
    }
#endif
    if (result != c2usb::result::ok)
    {
        LOG_ERR("Failed to commit TX datagram");
    }
    return result.to_int();
}

void cdc_ncm_ethernet::tx_buffer_available([[maybe_unused]] cdc::ncm::function& function)
{
    if (::atomic_get(&sender_waiting_) != 0)
    {
        events_handle().set(TX_DONE_FLAG);
    }
    clear_tx_stall();
}

void cdc_ncm_ethernet::transfer_retry_needed([[maybe_unused]] cdc::ncm::function& function)
{
    // the work retries, whenever it runs: one that is scheduled already isn't postponed
    work_handle().schedule(*work_queue_, 10ms);
}

::ethernet_hw_caps cdc_ncm_ethernet::driver_capabilities([[maybe_unused]] const ::device* dev)
{
    return ::ethernet_hw_caps(int(::ethernet_hw_caps::ETHERNET_LINK_10BASE)
#if CONFIG_C2USB_CDC_NCM_ETHERNET_PROMISC_MODE
                              | int(::ethernet_hw_caps::ETHERNET_PROMISC_MODE)
#endif
    );
}

int cdc_ncm_ethernet::driver_set_config(const ::device* dev, ::ethernet_config_type type,
                                        const ::ethernet_config* config)
{
    auto& self = by_device(dev);
    switch (type)
    {
    case ::ethernet_config_type::ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
        if (self.netif_ != nullptr)
        {
            // NOLINTBEGIN(cppcoreguidelines-pro-type-union-access): Zephyr ethernet_config API
            net_if_set_link_addr(self.netif_, config->mac_address.addr,
                                 sizeof(config->mac_address.addr), NET_LINK_ETHERNET);
            // NOLINTEND(cppcoreguidelines-pro-type-union-access)
        }
        else
        {
            LOG_WRN("Network interface not initialized, cannot set MAC address");
        }
        return 0;
#if CONFIG_C2USB_CDC_NCM_ETHERNET_PROMISC_MODE
    case ::ethernet_config_type::ETHERNET_CONFIG_TYPE_PROMISC_MODE:
        return 0;
#endif
    default:
        return -ENOTSUP;
    }
    return 0;
}

} // namespace usb::df::zephyr

using namespace usb::df::zephyr;

namespace
{
template <auto FUNC, typename TApiFunc>
struct ethernet_api_adapter
{
    // NOLINTNEXTLINE(readability-identifier-naming): same name as the specialization's function
    static constexpr auto call = FUNC;
};
template <auto FUNC, typename TRet, typename... Args>
struct ethernet_api_adapter<FUNC, TRet (*)(const ::device*, ::net_if*, Args...)>
{
    // Zephyr 4.5 added a net_if* argument to the ethernet_api callbacks,
    // this wrapper drops it, so the same driver functions fit both API versions
    static TRet call(const ::device* dev, [[maybe_unused]] ::net_if* iface, Args... args)
    {
        return FUNC(dev, args...);
    }
};
} // namespace
#define ETHERNET_API_FUNC(member, func)                                                            \
    ethernet_api_adapter<func, decltype(::ethernet_api::member)>::call

// NOLINTNEXTLINE(readability-identifier-naming): referenced from C
extern const ::ethernet_api c2usb_cdc_ncm_ethernet_api = {
    .iface_api = {.init = cdc_ncm_ethernet::driver_iface_init},
    .start = ETHERNET_API_FUNC(start, cdc_ncm_ethernet::driver_start),
    .stop = ETHERNET_API_FUNC(stop, cdc_ncm_ethernet::driver_stop),
    .get_capabilities = ETHERNET_API_FUNC(get_capabilities, cdc_ncm_ethernet::driver_capabilities),
    .set_config = ETHERNET_API_FUNC(set_config, cdc_ncm_ethernet::driver_set_config),
    .send = cdc_ncm_ethernet::driver_send,
};
