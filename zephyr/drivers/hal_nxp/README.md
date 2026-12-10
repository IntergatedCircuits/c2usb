# mcux_mac for Zephyr

Zephyr applications normally use c2usb's `udc_mac` (`CONFIG_C2USB_UDC_MAC`), on top of a Zephyr
UDC driver. On NXP SoCs, the `mcux_mac` of MCUXpresso SDK builds can be used instead
(`CONFIG_C2USB_MCUX_MAC`), on the MCUX USB device controller driver of `hal_nxp`, without a Zephyr
USB device driver. This allows testing the `mcux_mac` with Zephyr's test tools.

| SoCs         | Controller | Devicetree node    | VBUS detection                 |
|--------------|------------|--------------------|--------------------------------|
| K2x, K6x     | KHCI       | `nxp,kinetis-usbd` | no: VBUS is taken as present   |
| MCXN236      | EHCI       | `nxp,ehci`         | yes (`OTGSC.BSV`)              |

The controller is the `nxp,kinetis-usbd` node, or else the `nxp,ehci` one.

## Usage

Enable `CONFIG_C2USB_MCUX_MAC`. It can't be used together with a Zephyr USB device driver
(`CONFIG_UDC_DRIVER`, `CONFIG_USB_DEVICE_DRIVER`), as those would claim the same controller.

The `mcux_mac` runs in the USB interrupt, which the application connects before creating the c2usb
device:

```cpp
#include <usb/df/vendor/nxp/mcux_mac.hpp> // C2USB_MCUX_USB_NODE, the controller's node
#define USB_NODE C2USB_MCUX_USB_NODE

static auto& mac()
{
    static std::array<uint8_t, 128> ctrl_msg_buffer;
#if USB_DEVICE_CONFIG_EHCI
    static auto mac{usb::df::nxp::mcux_mac::ehci(ctrl_msg_buffer)};
#else
    static auto mac{usb::df::nxp::mcux_mac::khci(ctrl_msg_buffer)};
#endif
    return mac;
}

static void usb_isr(const void*)
{
    mac().handle_irq();
}

// ...
IRQ_CONNECT(DT_IRQN(USB_NODE), DT_IRQ(USB_NODE, priority), usb_isr, nullptr, 0);
```

## Contents

- `usb_device_config.h`: the driver configuration, the same as in MCUXpresso SDK builds with c2usb
  (low power mode and remote wakeup), with the controller and its endpoint count taken from the
  devicetree.
- `mcux_usb_zephyr.c`: the OSA critical sections the driver needs, and the USB clock (and PHY)
  setup, which the SoC and board setup only do for the Zephyr USB drivers.
- `CMakeLists.txt`: builds these with the driver of `hal_nxp`, in a copy that replaces its remote
  wakeup delay, as `patches/usb/0001-use-SDK-delay-for-wakeup.patch` does for MCUXpresso SDK
  builds: the driver times it with the SDK device handle's `hwTick`, which the `mcux_mac` doesn't
  have, so it would wait forever.
