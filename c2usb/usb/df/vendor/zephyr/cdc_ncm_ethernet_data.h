// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>

struct c2usb_cdc_ncm_ethernet_config
{
    const char* function_name;
};

#ifdef __cplusplus
namespace usb::df::cdc::ncm
{
class function;
}
using c2usb_cdc_ncm_ethernet_function = usb::df::cdc::ncm::function;
#else
typedef struct c2usb_cdc_ncm_ethernet_function c2usb_cdc_ncm_ethernet_function;
#endif

/* private base of the C++ class, the members follow its naming */
// NOLINTBEGIN(readability-identifier-naming)
struct c2usb_cdc_ncm_ethernet
{
    const struct c2usb_cdc_ncm_ethernet_config* config_;
    c2usb_cdc_ncm_ethernet_function* function_;
    struct net_if* netif_;
    struct k_work_delayable works_;
    struct k_work_q* work_queue_;
    struct k_event events_;
    atomic_t sender_waiting_;
    atomic_t tx_stalled_;
#if CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_MS > 0
    struct k_work idle_flush_;
    struct k_work_delayable timed_flush_;
#endif
    uint8_t mac_address[6];
};
// NOLINTEND(readability-identifier-naming)

/* use identical memory layout in C as the final c2usb_cdc_ncm_ethernet class */
struct c2usb_cdc_ncm_ethernet_driver_data
{
    void* const vtable;
    struct c2usb_cdc_ncm_ethernet driver_data;
};
