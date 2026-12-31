# Configurable Composite (c2) USB device library

![Native Build](https://github.com/IntergatedCircuits/c2usb/actions/workflows/cmake-multi-platform.yml/badge.svg)
![Zephyr Build](https://github.com/IntergatedCircuits/c2usb/actions/workflows/zephyr.yml/badge.svg)
![MCUXpresso Build](https://github.com/IntergatedCircuits/c2usb/actions/workflows/arm-gcc.yml/badge.svg)

This is a 2nd generation USB device library,
designed with an emphasis of maximum flexibility for configurability and composability.
The device framework is designed to scale well to designs of any complexity,
and to make the high level functionality as portable as possible.

The use of the C++(20) language is integral to the project's design.
That doesn't mean dynamic allocation or use of exceptions, but instead
accurate abstractions, encapsulation, type safety, polymorphism.

## Features

* USB 2.0(.1) specification compliant full and high-speed stack
* self-describing objects -> no manual implementation of any USB descriptors
* easily swappable device configurations

See the [device framework](c2usb/usb/df/README.md) documentation for the architecture of the USB stack.

## Platforms

The library integrates as a **west module** into the following platforms:
* NXP MCUXpresso (see [mcux](mcux) directory)
* Zephyr RTOS, both upstream and nRF Connect SDK (see [zephyr](zephyr) directory)

The guide on [API compatibility](docs/api-compatibility.md) describes how a single source tree
supports several Zephyr versions.

## Device classes

### ⌨️ HID - Human Interface Device Class

HID specification version 1.11 is fully supported, with extensive report descriptor tooling
via [hid-rp][hid-rp] library.

HID has outgrown itself from a pure USB class to a transport-independent protocol,
and so this library also provides alternative transports for HID applications,
which interact with the same high-level [application API](c2usb/hid/README.md).
The additional transport layers supported are:
* BLE (HID over GATT Protocol, including SCI support) - with a [Zephyr backend](c2usb/bluetooth/README.md)
* I2C (HID over I2C Protocol) - with an [STM32 target driver](c2usb/i2c/vendor/stm32)
  for Zephyr and STM32Cube projects

### 🔌 CDC-ACM - Serial Port

The Abstract Control Model of Communications Device Class is fully implemented.
Notably the notification endpoint can be marked as unused, skipping any hardware resource allocation,
but keeping compatibility with all hosts.

### 🌐 CDC-NCM - Networking over USB

The Network Control Model of Communications Device Class is the latest
of a range of networking over USB protocols, achieving the highest throughput of all.
It is widely supported on all major OSes, although Windows 10 support requires using it with Microsoft OS descriptors.
This implementation uses alternating buffers, and allows multiple datagrams in a single block for maximum throughput.
Network ports for **lwip** and **zephyr** are available, with flow control to avoid packet loss.

### 🔄 DFU - Firmware Update trigger

The runtime mode of Device Firmware Upgrade protocol is a simple, standardized way
to request the USB device to boot into its update mode.
It can operate without custom drivers when used with Microsoft OS descriptors.

## Vendor extensions

### 🌐 WebUSB

The [WebUSB specification][WebUSB] allows a supporting web browser to interact with a USB device
that advertises protocol support. USB devices can implement custom interfaces that are tailored
to a specific application scenario, and the browser can interact with the device
directly on USB request block level.

### 🪟 Microsoft OS descriptors and alternate enumeration

Microsoft OS descriptors version 2.0 is supported.
The main motivation to support this functionality is because
MS likes to make everybody else's life difficult.
In the case of USB, this means that in many cases the USB standardized device classes
don't get the correct OS driver assigned (even if it's available on the system, such as CDC-NCM on Windows 10),
or get a downgraded driver instead (such as HID gamepads getting DirectInput driver, except if manufactured by MS, see xinputhid.inf),
or no driver at all.
The only possible solution to deal with these is using [Windows Compatible IDs][WCID].
This is stored in the USB device's descriptors, and tells Windows which driver to load for the given USB function.

An even more advanced option is the possibility to define alternate configuration for Windows specifically.
When Windows enumerates the device, it detects this feature, and sets the device in alternate enumeration mode, allowing the device to define completely different configuration as for all other hosts.
This allows working around Windows compatibility issues without affecting compliant hosts.

### 🎮 Microsoft XBOX-360 controller interface

Microsoft XBOX-360 gamepad controller interface is implemented to leverage XInput driver on Windows
for gamepad applications without any user step. Combining this with Microsoft OS descriptors
makes it possible to have a USB device that either presents an HID or an XInput gamepad interface
towards the host computer, depending on its OS.

[project-structure]: https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2018/p1204r0.html
[hid-rp]: https://github.com/IntergatedCircuits/hid-rp
[WCID]: https://github.com/pbatard/libwdi/wiki/WCID-Devices
[WebUSB]: https://usb.spec.whatwg.org/
