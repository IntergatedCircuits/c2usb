# STM32 HAL I2C target driver

This directory contains an `i2c::slave` driver for STM32 microcontrollers,
which enables using the [HID over I2C](../../hid) device on them.
It's built on the STM32Cube HAL I2C and DMA drivers, operating the I2C peripheral
in target (slave) mode with DMA transfers.
Both STM32 I2C IP versions are supported:
- v1 IP (STM32F1, F2, F4, L1): configured with the bus clock frequency
- v2 IP (all other series): configured with a pre-computed `TIMINGR` register value

## Requirements

These apply to all integrations:
- The I2C peripheral needs one DMA channel for each direction (TX and RX),
  in normal (not circular) mode, with memory increment, and byte data width on both sides.
- The I2C interrupts and both DMA channel interrupts drive the HAL I2C state machine,
  so they must have **identical priority**.
- The HID application's callbacks are invoked from these interrupts.
  The application may call the HID API (e.g. `send_report()`) from any context
  that doesn't preempt them: interrupts of the same or lower priority, or thread context.
- Clock stretching must remain enabled, the driver relies on it while handling the address match.
- The DMA buffers aren't cache maintained by the driver. On cores with data cache (Cortex-M7),
  either disable the data cache, or place all buffers (the HID application's reports and
  the I2C HID device's buffer) in non-cacheable memory.

## STM32Cube integration

A standalone STM32Cube project uses the STM32CubeMX generated code to set up the peripherals,
and passes the generated I2C handle to the driver.
The [stm32-i2c-hid] project is a complete reference example of this integration.

## Zephyr integration

The Zephyr driver is configured entirely from the devicetree, and works without multithreading
(`CONFIG_MULTITHREADING=n`) as well.
Its use is illustrated by the [i2c-hid-keyboard](../../../../zephyr/examples/i2c-hid-keyboard) example.
It doesn't use zephyr's in-tree target driver as that doesn't support DMA transfers.

### Devicetree

The SoC's I2C node's compatible is overridden to select this driver instead of
the Zephyr STM32 I2C driver: `c2usb,stm32-i2c-v1-target` or `c2usb,stm32-i2c-v2-target`,
matching the SoC's `st,stm32-i2c-v1` or `st,stm32-i2c-v2` compatible.
These nodes form an `i2c-target` bus, and the HID over I2C function is described by a child node,
with the same `hid-over-i2c` compatible and properties as the Linux kernel uses
for the remote device on the controller side.

```dts
&dma1 {
	status = "okay";
};

&i2c2 {
	compatible = "c2usb,stm32-i2c-v2-target";
	clock-frequency = <I2C_BITRATE_STANDARD>;
	/* STM32CubeMX computed TIMINGR value for 48 MHz I2C clock */
	timings = <48000000 I2C_BITRATE_STANDARD 0x10A35D83>;
	dmas = <&dma1 4 (STM32_DMA_PERIPH_TX | STM32_DMA_PRIORITY_HIGH)>,
	       <&dma1 5 (STM32_DMA_PERIPH_RX | STM32_DMA_PRIORITY_HIGH)>;
	dma-names = "tx", "rx";
	status = "okay";

	i2c_hid: hid@a {
		compatible = "hid-over-i2c";
		reg = <0x0a>;
		hid-descr-addr = <0x0001>;
		int-gpios = <&gpioc 5 GPIO_ACTIVE_LOW>;
	};
};
```

- `timings` (v2 IP only, required): `<periph_clock clock-frequency timing>` triplets,
  same as in the `st,stm32-i2c-v2` binding. The entry matching the actual I2C clock rate
  and `clock-frequency` is applied, initialization fails if there is none.
- `dmas`: the DMA channel cells depend on the SoC's DMA controller binding,
  see the [v1](../../../../zephyr/dts/bindings/i2c/c2usb,stm32-i2c-v1-target.yaml) and
  [v2](../../../../zephyr/dts/bindings/i2c/c2usb,stm32-i2c-v2-target.yaml) bindings for examples.
- The interrupt priorities of the I2C node and the DMA channels must be identical,
  this is verified at build time.

### Configuration

Besides `hal_stm32`, the driver requires the [stm32header] Zephyr module in the west workspace
(as in [west4zephyr.yml](../../../../west4zephyr.yml)), to include the STM32Cube HAL headers.

Enable c2usb and HID over I2C in the application's `prj.conf`,
the driver (`CONFIG_C2USB_I2C_STM32`) is enabled automatically by the devicetree:

```
CONFIG_C2USB=y
CONFIG_C2USB_I2C_HID=y
```

### Code

```cpp
#include <i2c/hid/device.hpp>
#include <i2c/vendor/stm32/zephyr_i2c_slave.hpp>

#define I2C_HID_NODE DT_NODELABEL(i2c_hid)
BUILD_ASSERT(DT_ON_BUS(I2C_HID_NODE, i2c_target), "i2c_hid node must be on an I2C target bus");

int create_i2c_hid_device()
{
    auto* slave = C2USB_I2C_SLAVE_DT_GET(I2C_HID_NODE);
    if (slave == nullptr)
    {
        return -ENODEV;
    }
    static constexpr i2c::hid::product_info product_info{0x0102, 0x0304,
                                                         i2c::hid::version("1.0")};
    static auto buffer = i2c::hid::device::make_buffer<my_app::report_protocol>();
    static i2c::hid::device dev{my_app::instance(), product_info, buffer,
                                C2USB_I2C_HID_DT_PARAMS(I2C_HID_NODE)};
    return 0;
}
```

### Limitations

- `CONFIG_DCACHE` isn't supported, the build fails with it.
- DMAMUX is only supported with channel based DMA (e.g. STM32C0, G0, G4, L4+, WB),
  not with stream based DMA (STM32H7, MP1).

### Testing

The [hid_target_loopback](../../../../zephyr/tests/i2c/hid_target_loopback) twister test suite
verifies the driver and the HID over I2C device on hardware, by shorting two I2C peripherals
of the same chip, see the [tests README](../../../../zephyr/tests/README.md).

[stm32-i2c-hid]: https://github.com/IntergatedCircuits/stm32-i2c-hid
[stm32header]: https://github.com/IntergatedCircuits/stm32header
