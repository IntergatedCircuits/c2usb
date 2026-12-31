/* SPDX-License-Identifier: MPL-2.0 */
/*
 * MCUX USB device controller driver configuration for the mcux_mac in Zephyr applications.
 * The same settings as an MCUXpresso SDK build with c2usb (the SDK's KHCI or EHCI config
 * template, with the c2usb examples' low power mode and remote wakeup), except the endpoint
 * count, which comes from the devicetree. The controller is the KHCI of the nxp,kinetis-usbd
 * node, or else the EHCI of the nxp,ehci node.
 */
/* NOLINTBEGIN: the SDK's configuration macros, under its names */
#ifndef _USB_DEVICE_CONFIG_H_
#define _USB_DEVICE_CONFIG_H_

#include <zephyr/devicetree.h>

#if DT_HAS_COMPAT_STATUS_OKAY(nxp_kinetis_usbd)
#define C2USB_MCUX_USB_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(nxp_kinetis_usbd)
#define USB_DEVICE_CONFIG_KHCI (1U)
#define USB_DEVICE_CONFIG_EHCI (0U)
#elif DT_HAS_COMPAT_STATUS_OKAY(nxp_ehci)
#define C2USB_MCUX_USB_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(nxp_ehci)
#define USB_DEVICE_CONFIG_KHCI (0U)
#define USB_DEVICE_CONFIG_EHCI (1U)
#else
#error "no nxp,kinetis-usbd or nxp,ehci node for the mcux_mac"
#endif
#define USB_DEVICE_CONFIG_LPCIP3511FS (0U)
#define USB_DEVICE_CONFIG_LPCIP3511HS (0U)
#define USB_DEVICE_CONFIG_NUM                                                                      \
    (USB_DEVICE_CONFIG_KHCI + USB_DEVICE_CONFIG_EHCI + USB_DEVICE_CONFIG_LPCIP3511FS +             \
     USB_DEVICE_CONFIG_LPCIP3511HS)

/* the SDK's class drivers aren't used */
#define USB_DEVICE_CONFIG_HID (0U)
#define USB_DEVICE_CONFIG_CDC_ACM (0U)
#define USB_DEVICE_CONFIG_CDC_ECM (0U)
#define USB_DEVICE_CONFIG_CDC_RNDIS (0U)
#define USB_DEVICE_CONFIG_MSC (0U)
#define USB_DEVICE_CONFIG_AUDIO (0U)
#define USB_DEVICE_CONFIG_PHDC (0U)
#define USB_DEVICE_CONFIG_VIDEO (0U)
#define USB_DEVICE_CONFIG_CCID (0U)
#define USB_DEVICE_CONFIG_PRINTER (0U)
#define USB_DEVICE_CONFIG_DFU (0U)
#define USB_DEVICE_CONFIG_MTP (0U)

#define USB_DEVICE_CONFIG_SELF_POWER (1U)
#define USB_DEVICE_CONFIG_ENDPOINTS (DT_PROP(C2USB_MCUX_USB_NODE, num_bidir_endpoints))
#define USB_DEVICE_CONFIG_USE_TASK (0U)
#define USB_DEVICE_CONFIG_MAX_MESSAGES (8U)
#define USB_DEVICE_CONFIG_USB20_TEST_MODE (0U)
#define USB_DEVICE_CONFIG_CV_TEST (0U)
#define USB_DEVICE_CONFIG_COMPLIANCE_TEST (0U)

#define USB_DEVICE_CONFIG_KHCI_DMA_ALIGN_BUFFER_LENGTH (64U)
#define USB_DEVICE_CONFIG_EHCI_MAX_DTD (16U)
#define USB_DEVICE_CONFIG_EHCI_ID_PIN_DETECT (0U)
#define USB_DEVICE_CONFIG_KEEP_ALIVE_MODE (0U)
#define USB_DEVICE_CONFIG_BUFFER_PROPERTY_CACHEABLE (0U)

#define USB_DEVICE_CONFIG_LOW_POWER_MODE (1U)
#define USB_DEVICE_CONFIG_REMOTE_WAKEUP (1U)
#define USB_DEVICE_CONFIG_LPM_L1 (0U)

/* VBUS detection (Attach and Detach): the EHCI detects VBUS (OTGSC.BSV), the KHCI of the K2x
 * and K6x can't, so those devices run as USB powered ones, VBUS taken as present. */
#define USB_DEVICE_CONFIG_DETACH_ENABLE (USB_DEVICE_CONFIG_EHCI)
#define USB_DEVICE_CONFIG_ERROR_HANDLING (0U)

#ifdef CONFIG_C2USB_SOF
#define USB_DEVICE_CONFIG_SOF_NOTIFICATIONS (1U)
#else
#define USB_DEVICE_CONFIG_SOF_NOTIFICATIONS (0U)
#endif

#endif /* _USB_DEVICE_CONFIG_H_ */
/* NOLINTEND */
