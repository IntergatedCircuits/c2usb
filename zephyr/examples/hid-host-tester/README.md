# HID host tester

A keyboard that checks how well a host operating system interprets HID report descriptors.

The tester enumerates as a keyboard, over USB or BLE, once for each testcase.
Every testcase describes the same reports with a different report descriptor:
reordered items, 32-bit extended usages, global item stack use, delimiters, and other
constructs that the HID 1.11 specification allows, but hosts handle inconsistently.
For each one, the tester taps Caps Lock and checks that the host toggles the Caps Lock LED
in response. A host that misparses the descriptor either doesn't recognize the key press,
or doesn't send the LED report back in the expected format.

## Variants

| Variant | Transports | SDK | Configuration |
|---------|------------|-----|---------------|
| USB only | USB | upstream Zephyr or nRF Connect SDK | `prj.conf` |
| BLE + USB | USB and BLE (HID over GATT) | nRF Connect SDK only | `prj.conf` + `ble.conf` |

The BLE variant depends on nRF Connect SDK features (the SoftDevice Controller,
shorter connection intervals and subrating), so it doesn't build on upstream Zephyr.

## Building

Set up a c2usb workspace as described in the [Zephyr README](../../README.md),
with `west4zephyr.yml` for the USB only variant, or `west4nrfsdk.yml` for both variants.

### Zephyr driver patches

Apply c2usb's UDC driver fixes to the workspace's `zephyr` repository before building.
The tester detaches and reattaches for every testcase, also while the host has suspended the bus
after rejecting a descriptor, and the unpatched nRF UDC driver doesn't handle this:
closing the device while the bus is suspended hangs it for good.

The fixes are kept on a separate c2usb branch for each SDK, as patches to its Zephyr revision:

| Manifest | Zephyr | Branch |
|----------|--------|--------|
| `west4zephyr.yml` | upstream Zephyr | `udc-patches-zephyr` |
| `west4nrfsdk.yml` | nRF Connect SDK fork | `udc-patches-ncs` |

From the workspace folder, after `west update && west patch`:

```shell
# udc-patches-zephyr for upstream Zephyr, udc-patches-ncs for the nRF Connect SDK
branch=udc-patches-ncs
git -C c2usb fetch https://github.com/IntergatedCircuits/c2usb "$branch"
patches=$(mktemp -d)
git -C c2usb archive FETCH_HEAD patches/zephyr | tar -x -C "$patches"
git -C zephyr am --ignore-space-change "$patches"/patches/zephyr/*.patch
rm -r "$patches"
```

`git am` adds the patches as commits on top of the checked out Zephyr revision,
so it needs a git user name and email to be configured.
`git -C zephyr log --oneline` lists them, and `west update` removes them again:
apply them anew after every `west update`.
If a patch doesn't apply, `git -C zephyr am --abort` restores the previous state.

USB only:

```shell
west build -b nrf52840dk/nrf52840 --sysbuild c2usb/zephyr/examples/hid-host-tester
```

BLE + USB (nRF Connect SDK):

```shell
west build -b nrf52840dk/nrf52840 --sysbuild c2usb/zephyr/examples/hid-host-tester \
    -- -DEXTRA_CONF_FILE=ble.conf
```

`sample.yaml` lists the supported boards: `c2usb.hid-host-tester` is the USB only variant,
`c2usb.hid-host-tester.ble` the BLE + USB variant.

### Options

`CONFIG_HID_HOST_TESTER_MAC_KEYBOARD` selects which keyboard type the tester identifies as
to macOS (see [macOS](#macos)): `ANSI`, `ISO` (default), `JIS`, or `NONE` to skip the step.

## Controls and indicators

The tester uses the board's first two buttons (`INPUT_KEY_0`, `INPUT_KEY_1`)
and its first two LEDs. On the Nordic development kits these are labelled as follows:

| Board label | Function |
|-------------|----------|
| Button 1 | Switch between USB and BLE, and restart the test run (BLE + USB variant only) |
| Button 2 | Answer the macOS Keyboard Setup Assistant |
| LED1 | On while waiting for Button 2 (macOS keyboard identification) |
| LED2 | On while advertising over BLE |

The results are printed to the board's console (the UART, e.g. the DK's virtual COM port).
The same console offers a shell command to restart the test run:

```text
tester transport usb
tester transport ble
```

## Running the tests

1. Connect the board's USB device port to the host under test,
   and open the console on the debug port.
2. The tester starts over USB with testcase 1. For each testcase it:
   1. enumerates with the testcase's report descriptor,
   2. waits for the host's first LED report (up to 2 s),
   3. taps Caps Lock twice, and expects the LED state to toggle after each tap,
   4. logs the result, detaches shortly, and continues with the next testcase.
3. When all testcases are done, the tester prints a summary:

   ```text
   Test run complete: 24/25 passed
   ```

A passed test logs `Test 3/25 passed: An Input item with a data size of zero bytes (612 ms)`.
A failed one names the reason:

| Message | Meaning |
|---------|---------|
| `(LED toggled 0/2 times)` | The host didn't react to Caps Lock: it misparsed the input report, or doesn't send LED reports for this descriptor. |
| `(LED toggled 1/2 times)` | The host reacted once, but not consistently. |
| `(host did not configure the device)` | VBUS is present, but the host didn't enumerate the device within the timeout (5 s). |
| `(host started no HID session)` | The host connected, but didn't use the HID interface within the timeout (5 s over USB, 15 s over BLE): it most likely rejected the descriptor. |
| `(input report not sent: <error>)` | The tester couldn't deliver the key press, e.g. the BLE host didn't subscribe to the input report. |

The Caps Lock state on the host is the same after a passed test as before it.

### Boot protocol hosts

A host that selects the boot protocol, such as a PC's firmware setup, ignores the report descriptor.
The tester then stops after that testcase, and the summary shows `1/1`.

### macOS

macOS opens the Keyboard Setup Assistant for a keyboard it doesn't know yet.
The tester detects macOS by its non-zero idle rate request over USB, then lights LED1 and waits.
When the assistant shows, press Button 2: the tester answers both of its prompts,
the key right of the left Shift key, then the key left of the right Shift key,
according to `CONFIG_HID_HOST_TESTER_MAC_KEYBOARD`.

This happens once per test run, on the first testcase (the second one for `JIS`,
as its key is outside the first descriptor's key range).
macOS remembers the keyboard type for the VID/PID, so later testcases don't ask again.
If the Mac already knows the tester, either press Button 2 anyway (the keys go to the focused
application), or build with `CONFIG_HID_HOST_TESTER_MAC_KEYBOARD_NONE=y`.

### BLE

Switch to BLE with Button 1 or `tester transport ble`, then pair the host with the advertised
`hid-host-tester <n>` device, where `<n>` is the testcase number.
Pairing uses "Just Works", no passkey is needed.

Bonded hosts cache the report descriptor, so the tester uses a new identity (address)
for every testcase, to make the host read the new descriptor.
This means that each testcase appears as a new device on the host, and has to be paired again.
Remove the old `hid-host-tester` entries from the host's Bluetooth devices after a test run.

## Testcases

| # | Description |
|---|-------------|
| 1 | HID standard report descriptor (the example of the HID 1.11 specification) |
| 2 | hid-rp default report descriptor (same reports, different item order) |
| 3 | An Input item with a data size of zero bytes |
| 4 | 32-bit extended application usage value, no page |
| 5 | 32-bit extended application usage value, dummy page |
| 6 | 32-bit extended data usage value, no page |
| 7 | 32-bit extended application and data usage values, no page |
| 8 | 32-bit extended data usage value, dummy page |
| 9 | application usage first, usage page after |
| 10 | dummy usage page before, actual usage page after application usage |
| 11 | dummy usage page before application usage, actual usage page popped from global item stack |
| 12 | more data fields than usages |
| 13 | one usage applies to multiple data fields |
| 14 | usage delimiters on non-array data fields |
| 15 | data usages first, usage page after |
| 16 | dummy usage page before, actual usage page after data usages |
| 17 | dummy usage page before data usages, actual usage page popped from global item stack |
| 18 | item data stored in more bytes than needed |
| 19 | (informational) 1-byte Logical Maximum with the top bit set |
| 20 | physical limits and units on data fields |
| 21 | string and designator indices on data fields |
| 22 | key code array with Logical Minimum and Usage Minimum of 1 |
| 23 | modifiers as separate data items |
| 24 | key codes as two arrays |
| 25 | LED usages as a list |

Testcase 19 is informational: the HID specification defines logical limits as signed,
so its Logical Maximum of `0xDD` in a single byte reads as -35, and the descriptor is invalid.
Many keyboards on the market encode their key code range like this, though,
so the result shows whether the host tolerates it.

### Adding testcases

Testcases are defined in [src/testcases.hpp](src/testcases.hpp) with the
[hid-rp](https://github.com/IntergatedCircuits/hid-rp) descriptor builder.
Every testcase must define the same reports as `REPORT_DESCRIPTOR`:
an 8 byte input report and a 1 byte output report, without report ID,
as the USB endpoints and the BLE GATT service are created once, from that descriptor.
A `static_assert` enforces this at compile time, and names the offending testcase.

The tester always sends the input report in the layout of `REPORT_DESCRIPTOR`
(modifiers, reserved byte, 6 key codes), with Caps Lock (`0x39`) in the first key code slot.
A testcase passes when the host interprets that as a Caps Lock press,
so a descriptor may lay out the bits differently, as long as that holds.
