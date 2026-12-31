# HID application API

The `hid` namespace separates what a HID device does from how it's connected to the host.
A HID application is written once, and works over any of the supported transports:

| Transport | Class | Example |
|-----------|-------|---------|
| USB | `usb::df::hid::function` | [Zephyr](../../zephyr/examples/usb-keyboard), [MCUXpresso](../../mcux/examples/usb-keyboard) |
| Bluetooth LE | `bluetooth::hid_over_gatt::service_instance` | [ble-keyboard](../../zephyr/examples/ble-keyboard), see the [Bluetooth README](../bluetooth/README.md) |
| I2C | `i2c::hid::device` | [i2c-hid-keyboard](../../zephyr/examples/i2c-hid-keyboard), see the [STM32 driver README](../i2c/vendor/stm32/README.md) |

All these examples use the same application, [simple_keyboard](example/simple_keyboard.hpp).

## Concepts

- `hid::application` defines the kind of the device by its report descriptor.
  It creates a session when a host starts using the device, and destroys it when the host is gone.
- `hid::session` is the connection to a single host: it sends and receives the reports.
- `hid::transport` is the interface that the classes above implement. Applications don't use it directly.

The report descriptors and the matching report structures are created with the [hid-rp][hid-rp] library,
which also verifies the descriptor at compile time.

## Writing an application

This is a complete mouse application, using the ready-made report of hid-rp:

```cpp
#include <atomic>
#include <optional>
#include <hid/app/mouse.hpp>
#include <hid/application.hpp>

class my_mouse : public hid::application
{
  public:
    using report = hid::app::mouse::pointer_report<>;

    static my_mouse& instance()
    {
        static my_mouse inst;
        return inst;
    }

    c2usb::result move(int8_t x, int8_t y)
    {
        if (!session_)
        {
            return c2usb::result::not_connected;
        }
        return session_->move(x, y);
    }

  private:
    class session final : public hid::session
    {
      public:
        using hid::session::session;

        c2usb::result move(int8_t x, int8_t y)
        {
            if (busy_.exchange(true))
            {
                // the report is still being sent, it must not be changed
                return c2usb::result::device_or_resource_busy;
            }
            report_->x = x;
            report_->y = y;
            auto result = send_report(&*report_);
            if (result != c2usb::result::ok)
            {
                busy_ = false;
            }
            return result;
        }

        void send_report_callback(hid::report::selector, c2usb::result) override { busy_ = false; }

        // there are no OUTPUT or FEATURE reports
        void set_report(hid::report::type, const std::span<const uint8_t>&) override {}

        std::span<const uint8_t> get_report(hid::report::selector select,
                                            const std::span<uint8_t>&) override
        {
            if (select == report::selector())
            {
                return {report_->data(), sizeof(*report_)};
            }
            return {};
        }

      private:
        c2usb::usb_transfer_buffer<report> report_{};
        std::atomic<bool> busy_{};
    };

    my_mouse()
        : hid::application(hid::report_protocol::from_descriptor<
                           hid::app::mouse::app_report_descriptor<>()>())
    {}
    hid::session& start(const hid::session::params& params) override
    {
        return session_.emplace(params);
    }
    void stop(hid::session&) override { session_.reset(); }

    std::optional<session> session_;
};
```

To use it over USB, create a function for it, and add that to the device's configuration:

```cpp
static usb::df::hid::function usb_mouse{my_mouse::instance(), "mouse"};

static const auto config = usb::df::config::make_config(
    config_header, usb_mouse.config_entry(speed, usb::endpoint::address(0x81),
                                          usb::endpoint::interval::from_rate(speed, 1ms)));
```

## Reports

| Report type | Direction | How it's transferred |
|-------------|-----------|----------------------|
| INPUT | to the host | `send_report()`, then `send_report_callback()` when it's done. The host can also ask for it with `get_report()` |
| OUTPUT | from the host | `receive_report()` provides the buffer, `set_report()` delivers the data |
| FEATURE | both | the same as OUTPUT from the host, `get_report()` to the host |

- **Sending:** the data is sent from where it is, so it must stay valid and unchanged until
  `send_report_callback()`. Wait for that before sending the next one: USB and I2C only accept
  one report at a time, and return `device_or_resource_busy` otherwise.
- **Receiving:** a buffer is used for one report only. Provide the first one in the session's
  constructor, and call `receive_report()` again in `set_report()`.
  OUTPUT and FEATURE reports have separate buffers.
- **Report IDs:** when the descriptor uses them, the ID is the first byte of the data
  in both directions, on every transport.
- **Buffers:** hold the reports in `c2usb::usb_transfer_buffer`, which aligns them as the USB drivers need.

## Sessions

- The host controls the link, so a session may be stopped at any time. The requests of a stopped
  session fail with `connection_reset`.
- `start()`, `stop()` and the session's callbacks run in the transport's context, which may be
  an interrupt: **they must not block**.
- The requests, such as `send_report()`, may be called from any context, including the callbacks.
  But if another thread may be using the session when `stop()` is called, the application must
  protect it from being destroyed meanwhile. The examples here leave this out for simplicity.
- `suspend_callback()` tells when the host suspends or resumes the link.
- When the host switches between the report and the boot protocol, the session is replaced by a new one.
  `protocol()` tells which one is used. This needs `CONFIG_C2USB_HID_BOOT_PROTOCOL`,
  and is available over USB and Bluetooth LE.

## Differences between the transports

| | USB | Bluetooth LE | I2C |
|-|-----|--------------|-----|
| Sessions at the same time | 1 | 1 for each connection | 1 |
| `cancel_report_send()` | only while suspended | not supported | supported |
| OUTPUT or FEATURE report without a buffer | delivered from the control buffer\* | rejected | rejected |

\* Unless the report is received through an OUT endpoint, where the host has to wait for a buffer.

An application that keeps a single session, like the ones above, can only serve one host at a time.
To use it with several Bluetooth LE connections, or on several transports at once,
create a separate session object in each `start()` call. `session::channel()` tells the transport.

[hid-rp]: https://github.com/IntergatedCircuits/hid-rp
