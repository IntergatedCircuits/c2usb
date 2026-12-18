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

### hid-host-tester

✅ ncs ✅ zephyr (USB only) / ✅ ncs ❌ zephyr (BLE + USB)

A keyboard that tests how the host interprets various HID report descriptors,
by re-enumerating with each one, and checking the host's Caps Lock LED feedback.
See its [README](examples/hid-host-tester/README.md) for usage.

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
# fetch all dependencies, then apply c2usb's patches to them (always run these together)
west update && west patch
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
west update && west patch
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
