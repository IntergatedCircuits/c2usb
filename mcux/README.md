# NXP MCUXpresso SDK support

This library integrates into MCUXpresso SDK builds as a west module.
The contents of this directory tree are for supporting this SDK.

## Features

`CONFIG_C2USB=y` enables the library. The rest is opt-in, with these options:

| Option | Feature |
|--------|---------|
| [`CONFIG_C2USB_MCUX_MAC`][kconfig-nxp] | USB device on the SDK's controller drivers. Selects the device framework, with all its device classes and vendor extensions |
| [`CONFIG_C2USB_MCUX_USB_COEXISTENCE`][kconfig-nxp] | Use the SDK's own USB stack in the same firmware. Needs a source change in the SDK, see the option's help |
| [`CONFIG_C2USB_SOF`](../c2usb/Kconfig) | Deliver start-of-frame notifications to the functions that request them |
| [`CONFIG_C2USB_HID_BOOT_PROTOCOL`](../c2usb/hid/Kconfig) | Boot protocol support for HID keyboards and mice |
| [`CONFIG_C2USB_LWIP_NCM_NETIF`][kconfig-lwip] | CDC-NCM function as an lwIP network interface, on FreeRTOS. Needs `CONFIG_MCUX_COMPONENT_middleware.lwip` |
| [`CONFIG_C2USB_LWIP_NCM_NETIF_TX_TIMEOUT_MS`][kconfig-lwip] | Set the link down if the host doesn't read for this long (1000 ms by default). 0 waits without a limit |

Suspend and remote wakeup need the SDK's `CONFIG_USB_DEVICE_CONFIG_LOW_POWER_MODE` and
`CONFIG_USB_DEVICE_CONFIG_REMOTE_WAKEUP` options as well.

## Supported boards

The examples are built for these boards in CI:

| Board | USB controller | `mcux_mac` factory |
|-------|----------------|--------------------|
| `frdmmcxn236` | EHCI, high speed | `mcux_mac::ehci()` |
| `frdmk22f` | KHCI, full speed | `mcux_mac::khci()` |

Controllers of the LPCIP3511 type are supported by `mcux_mac::lpcip3511()`, but no example uses it.
The [manifest](../west4mcuxsdk.yml) only fetches the Kinetis and MCX devices,
extend its `name-allowlist` for other device lines.

## Getting started

You need a basic understanding of the [platform][mcuxpresso], and usage of the [`west`][west] tool.

### 1. Create the workspace

Initialize the workspace folder (``c2usb-workspace``), where this repository
and all SDK modules will be cloned:

```shell
west init -m https://github.com/IntergatedCircuits/c2usb c2usb-workspace -mf west4mcuxsdk.yml
cd c2usb-workspace
# fetch all required dependencies and apply any patches (always run these in a chain)
west update && west patch
```

### 2. Build an example

Set `ARM_GCC_DIR` to the root directory of the Arm GNU toolchain (the one that contains `bin`),
then build with the board's name and the `debug` or `release` preset:

```shell
export ARM_GCC_DIR=/path/to/arm-gnu-toolchain
cd c2usb/mcux/examples/usb-keyboard
west build -d build_frdmmcxn236 -b frdmmcxn236 -- --preset release
```

The [arm-gcc](../.github/workflows/arm-gcc.yml) github action builds all examples this way.

### 3. Flash it to the board

With the board connected through its debug probe (LinkServer by default, add `-r jlink` for J-Link):

```shell
west flash -d build_frdmmcxn236
```

Then connect the board's USB device port to your computer.

### Developing with VS Code

With **MCUXpresso for VS Code**, open [mcux.code-workspace](mcux.code-workspace).
This allows building, running and debugging the [examples](examples).

## Examples

### usb-keyboard

A straightforward USB HID keyboard to illustrate a minimal project integration.
Use the button on the board to trigger a caps lock press, and observe as the host changes the caps lock state on the board's LED.

### usb-ncm-lwip

This example exposes the board as a USB NCM network adapter and serves the MCUX SDK's shared lwIP HTTPSRV webpage.
The HTTP server helpers and generated website files are included directly from `mcuxsdk/examples/lwip_examples/httpsrv_common`.

The board uses `192.0.2.1/24`. Configure the host's USB NCM adapter with an address in that subnet, such as
`192.0.2.2/24`, then open `http://192.0.2.1/index.html`.
On Linux, [setup-linux-network.sh](examples/usb-ncm-lwip/setup-linux-network.sh) does this configuration.

[kconfig-nxp]: ../c2usb/usb/df/vendor/nxp/Kconfig
[kconfig-lwip]: ../c2usb/usb/df/vendor/lwip/Kconfig
[mcuxpresso]: https://mcuxpresso.nxp.com/mcuxsdk/latest/html/index.html
[west]: https://docs.zephyrproject.org/latest/develop/west/index.html
