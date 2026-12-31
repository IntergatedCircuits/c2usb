# Zephyr-RTOS support

c2usb integrates into Zephyr applications as a [west][west] module.
This directory holds the related build integration, devicetree bindings,
example applications and tests.

## Prerequisites

You need a working Zephyr development environment, and a basic understanding of
the [Zephyr framework][zephyr] and the [`west`][west] tool.
If you're new to Zephyr, follow its [Getting Started Guide][zephyr-gsg] first:
it installs `west`, the Python dependencies and the Zephyr SDK toolchain.
(For the nRF Connect SDK, its own [installation guide][ncs-install] provides the same.)

## Choosing an SDK

c2usb supports two Zephyr based SDKs. Each has its own west manifest file in the repository root,
which selects the SDK version and the modules to fetch:

| SDK | Manifest | Targets |
|-----|----------|---------|
| upstream [Zephyr][zephyr] | `west4zephyr.yml` | Nordic, STM32, NXP |
| [nRF Connect SDK][ncs] | `west4nrfsdk.yml` | Nordic |

Pick the nRF Connect SDK (ncs) for Bluetooth LE applications on Nordic chips,
and upstream Zephyr for everything else. The examples below show which SDKs they work with.

## Features

`CONFIG_C2USB=y` enables the library, and sets C++20 as the default language standard.
The rest is opt-in, by enabling the options of the features that the application uses.
The tables list the main options, see the linked Kconfig files for all of them.
Most components also have their own `CONFIG_<component>_LOG_LEVEL_*` options.

### USB device

The USB device framework (`CONFIG_C2USB_DF`) is selected by either MAC driver below. It includes
the HID, CDC-ACM, CDC-NCM and DFU classes, and the Microsoft OS, XInput and WebUSB extensions,
which have no options of their own: the application uses them from code.

| Option | Feature |
|--------|---------|
| [`CONFIG_C2USB_UDC_MAC`][kconfig-zephyr] | Run on Zephyr's UDC drivers: the default choice for USB applications |
| [`CONFIG_C2USB_MCUX_MAC`](drivers/hal_nxp/README.md) | Run on NXP's MCUX controller driver instead, without a Zephyr UDC driver (K2x, K6x, MCXN236) |
| [`CONFIG_C2USB_UDC_VBUS`](drivers/usb/udc_vbus/README.md) | Detect VBUS with a GPIO, if the UDC driver can't. Enabled by default when the `zephyr_udc0` node has `vbus-gpios` |
| [`CONFIG_C2USB_SOF`][kconfig-common] | Deliver start-of-frame notifications to the functions that request them |

With `CONFIG_C2USB_UDC_MAC`:

| Option | Default | Setting |
|--------|---------|---------|
| `CONFIG_C2USB_UDC_MAC_INITIAL_POWER_OFF` | `y` on Nordic | Only connect to the bus once the UDC driver reports VBUS |
| `CONFIG_C2USB_UDC_MAC_THREAD_STACK_SIZE` | 1024 | Stack size of the USB device thread |

### Shell and MCUmgr over USB serial port

| Option | Feature |
|--------|---------|
| [`CONFIG_C2USB_SHELL_BACKEND`][kconfig-shell] | Zephyr shell on a CDC-ACM function |
| [`CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT`][kconfig-shell] | MCUmgr SMP commands on the same port as the shell |
| [`CONFIG_C2USB_MCUMGR_SMP_CONSOLE`][kconfig-smp] | MCUmgr SMP on a dedicated CDC-ACM function |

The buffer sizes, the SMP MTUs, the function names and the shell prompt are configurable.
The buffers are larger by default when the UDC driver supports high speed.

### Networking over USB

[`CONFIG_C2USB_CDC_NCM_ETHERNET`][kconfig-ncm] provides a CDC-NCM function as a Zephyr Ethernet interface,
for a [`c2usb,cdc-ncm-ethernet`](dts/bindings/ethernet/c2usb,cdc-ncm-ethernet.yaml) devicetree node.

| Option | Default | Setting |
|--------|---------|---------|
| `CONFIG_C2USB_CDC_NCM_ETHERNET_TX_HOLD_MS` | 2 | Longest time to hold back packets, to send several in one transfer when the CPU is busy. 0 sends each at once, and saves a thread |
| `CONFIG_C2USB_CDC_NCM_ETHERNET_TX_TIMEOUT_MS` | 1000 | Turn the carrier off if the host doesn't read for this long. 0 waits without a limit |
| `CONFIG_C2USB_CDC_NCM_ETHERNET_PROMISC_MODE` | `n` | Promiscuous mode support |

### HID over other transports

The same [HID application](../c2usb/hid/README.md) can be used over USB, I2C and Bluetooth LE.
See [Bluetooth support](../c2usb/bluetooth/README.md) for the latter.

| Option | Feature |
|--------|---------|
| [`CONFIG_C2USB_HID_BOOT_PROTOCOL`](../c2usb/hid/Kconfig) | Boot protocol support for keyboards and mice, over USB and Bluetooth LE |
| [`CONFIG_C2USB_I2C_HID`](../c2usb/i2c/Kconfig) | HID over I2C device |
| [`CONFIG_C2USB_I2C_STM32`](../c2usb/i2c/vendor/stm32/README.md) | STM32 I2C target driver with DMA. Enabled by default when the devicetree has a node for it |

[kconfig-common]: ../c2usb/Kconfig
[kconfig-zephyr]: ../c2usb/usb/df/vendor/zephyr/Kconfig
[kconfig-shell]: ../c2usb/usb/df/vendor/zephyr/Kconfig.shell
[kconfig-smp]: ../c2usb/usb/df/vendor/zephyr/Kconfig.smp_console
[kconfig-ncm]: ../c2usb/usb/df/vendor/zephyr/Kconfig.cdc_ncm

## Examples

### usb-keyboard

✅ ncs ✅ zephyr

A straightforward USB HID keyboard to illustrate a minimal project integration.
Use the button on the board to trigger a caps lock press,
and observe as the host changes the caps lock state on the board's LED.

### usb-shell

✅ ncs ✅ zephyr

Demonstrating USB serial port functionality with shell access to the Zephyr OS.
Supports full and high-speed device targets.

### usb-ncm-zperf

✅ ncs ✅ zephyr

A USB NCM networking device with zperf functionality enabled.
Refer to the [zperf documentation][zperf] on its usage.

### ble-keyboard

✅ ncs ❌ zephyr

A straightforward BLE HID keyboard. UART shell access is needed to complete BLE pairing:
`bt passkey XXXXXX`
Use the button on the board to trigger a caps lock press,
and observe as the host changes the caps lock state on the board's LED.

### i2c-hid-keyboard

❌ ncs ✅ zephyr

An HID over I2C keyboard, using the c2usb STM32 I2C target driver.
The `minimal.conf` configuration demonstrates the minimal code size achievable.

## Getting started

### 1. Create the workspace

Initialize a workspace folder (``c2usb-workspace``) with the manifest of your chosen SDK.
This clones c2usb, then fetches Zephyr and all required modules next to it:

```shell
west init -m https://github.com/IntergatedCircuits/c2usb c2usb-workspace -mf west4zephyr.yml
cd c2usb-workspace
# fetch all dependencies
west update
```

### 2. Build an example

Examples are built with `west build`, giving the board name with `-b`,
and a separate build directory for each board with `-d`:

```shell
cd c2usb/zephyr/examples
# with upstream Zephyr, for the NXP FRDM-MCXN236 board
west build -b frdm_mcxn236/mcxn236 -d usb-keyboard/build-frdm_mcxn236 usb-keyboard
# with the nRF Connect SDK, for the nRF52840 DK board
west build -b nrf52840dk/nrf52840 -d usb-keyboard/build-nrf52840dk usb-keyboard
```

### 3. Flash it to the board

With the board connected through its debug probe:

```shell
west flash -d usb-keyboard/build-frdm_mcxn236
```

Then connect the board's USB device port to your computer.

## Developing with VS Code

Open the workspace file of your SDK:
[zephyr.code-workspace](zephyr.code-workspace) for upstream Zephyr, or
[ncs.code-workspace](ncs.code-workspace) for the nRF Connect SDK.
Opening a workspace selects its manifest file and updates the dependencies.

Use `west vscode` to generate the C/C++ indexer configuration from a successful build.
The `--build` and `--debug` arguments additionally create a build task and a debug launch configuration:

```shell
west vscode -d usb-keyboard/build-frdm_mcxn236 --build "usb-keyboard" --debug "usb-keyboard"
```

## Switching between SDKs

The same workspace can be switched to the other SDK by changing its manifest file:

```shell
west config manifest.file west4nrfsdk.yml
west update
```

Both SDKs check out Zephyr and its modules at the same paths, so `west update` replaces them,
and existing build directories need to be rebuilt pristine (`west build -p`).

## Testing

The samples and tests are built and run with [twister][twister].
Each SDK has an argument file, `twister-<sdk>.args`, which selects its platforms
in integration mode: each sample and test is only built for the platforms that are listed
both in the argument file and in its own `integration_platforms`.
This is how the [zephyr](../.github/workflows/zephyr.yml) github action runs, for each SDK:

```shell
cd c2usb/zephyr
west twister +twister-zephyr.args -T . -O build/twister --inline-logs
```

See [tests/README.md](tests/README.md) for running individual tests, coverage, and hardware tests.

When adding a new board to a sample, add it to the sample's `platform_allow`, and,
for CI coverage, to its `integration_platforms` and to the SDK's argument file as well.
Only boards that are known to both SDKs can be used in `platform_allow`,
since twister rejects unknown platforms.
The BLE sample is skipped with upstream Zephyr, since it declares `modules: [nrf]`
in its `sample.yaml`.

[zephyr]: https://docs.zephyrproject.org/latest/index.html
[zephyr-gsg]: https://docs.zephyrproject.org/latest/develop/getting_started/index.html
[west]: https://docs.zephyrproject.org/latest/develop/west/index.html
[twister]: https://docs.zephyrproject.org/latest/develop/test/twister.html
[ncs]: https://docs.nordicsemi.com/bundle/ncs-latest/page/nrf/index.html
[ncs-install]: https://docs.nordicsemi.com/bundle/ncs-latest/page/nrf/installation.html
[zperf]: https://docs.zephyrproject.org/latest/services/connectivity/networking/api/zperf.html
