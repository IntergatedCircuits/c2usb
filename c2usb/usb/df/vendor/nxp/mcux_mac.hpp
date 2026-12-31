// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <span>
#include "usb/df/mac.hpp"
#include <usb_device_config.h>

#define C2USB_HAS_NXP_KHCI (USB_DEVICE_CONFIG_KHCI)
#define C2USB_HAS_NXP_EHCI (USB_DEVICE_CONFIG_EHCI)
#define C2USB_HAS_NXP_LPCIP3511 (USB_DEVICE_CONFIG_LPCIP3511FS or USB_DEVICE_CONFIG_LPCIP3511HS)
#define C2USB_HAS_NXP_DWC3 (0)
// a controller that runs at high-speed is built in
#define C2USB_HAS_NXP_HIGH_SPEED                                                                   \
    (C2USB_HAS_NXP_EHCI or USB_DEVICE_CONFIG_LPCIP3511HS or C2USB_HAS_NXP_DWC3)

#if (C2USB_HAS_NXP_KHCI or C2USB_HAS_NXP_EHCI) and                                                 \
    ((C2USB_HAS_NXP_KHCI + C2USB_HAS_NXP_EHCI + C2USB_HAS_NXP_LPCIP3511 + C2USB_HAS_NXP_DWC3) > 1)
#include <usb.h> // the controller index, to tell KHCI and EHCI apart at runtime
#endif

// NOLINTNEXTLINE(bugprone-reserved-identifier,readability-identifier-naming): the SDK's
struct _usb_device_callback_message_struct;

namespace usb::df::nxp
{
struct controller_interface;

/// @brief  The mcux_mac implements the MAC interface to the NXP USB device stack.
///         The USB dispatch context is the USB ISR: the bus events, the completions, and the
///         endpoint open and close calls all run there. Endpoint calls (ep_send(), ep_receive(),
///         ep_cancel(), ep_change_stall()) may come from threads as well, following the endpoint
///         protocol of df::mac, whose atomic section masks the USB IRQ.
class mcux_mac : public df::mac
{
  public:
    void process_notification(const ::_usb_device_callback_message_struct& message);

    /// @brief  The USB IRQ handler of the application must call this.
    void handle_irq();

    [[nodiscard]] int controller_id() const { return index_; }

#if C2USB_HAS_NXP_KHCI
    static mcux_mac khci(const std::span<uint8_t>& control_buffer);
#endif // C2USB_HAS_NXP_KHCI

#if C2USB_HAS_NXP_EHCI
    static mcux_mac ehci(const std::span<uint8_t>& control_buffer);
#endif // C2USB_HAS_NXP_EHCI

#if C2USB_HAS_NXP_LPCIP3511
    static mcux_mac lpcip3511(const std::span<uint8_t>& control_buffer,
                              usb::speed speed = usb::speed::FULL);
#endif // C2USB_HAS_NXP_LPCIP3511

#if C2USB_HAS_NXP_DWC3
    static mcux_mac dwc3(const std::span<uint8_t>& control_buffer);
#endif // C2USB_HAS_NXP_DWC3

#if CONFIG_C2USB_MCUX_USB_COEXISTENCE
    static inline bool notification_routing{};
#endif

  protected:
    constexpr mcux_mac(int usb_controller_index, const controller_interface& driver,
                       const std::span<uint8_t>& control_buffer)
        : mac(initial_power_state()), driver_(driver), index_(usb_controller_index)
    {
        set_control_buffer(control_buffer);
    }

  private:
    /// @brief  Without the Attach and Detach notifications nothing tells the MAC about VBUS, so
    ///         it's taken as present, as on a bus-powered device. Otherwise the device would
    ///         stay unpowered until the first bus reset, and miss a suspend before it.
    static constexpr power::state initial_power_state()
    {
#if defined(USB_DEVICE_CONFIG_DETACH_ENABLE) && (USB_DEVICE_CONFIG_DETACH_ENABLE > 0U)
        return power::state::L3_OFF;
#else
        return power::state::L2_SUSPEND;
#endif
    }

    void* handle_{};
    const controller_interface& driver_;
    int index_; // usb_controller_index_t
    // whether the controller is running (attached), the USB ISR changes it to follow active()
    bool running_{};
#if (defined(USB_DEVICE_CONFIG_SOF_NOTIFICATIONS) && (USB_DEVICE_CONFIG_SOF_NOTIFICATIONS > 0U))
    uint32_t sof_ticks_{}; // only used in the ISR
#endif

    [[nodiscard]] void* handle() const { return handle_; }

    void process_bus_reset();
    void process_bus_state(uint8_t code);
    void process_ep_notification(const ::_usb_device_callback_message_struct& message);
    void process_control_notification(usb::endpoint::address addr,
                                      const ::_usb_device_callback_message_struct& message);
    void apply_attachment();
    /// @brief  Makes the controller report Resume on bus activity, as after its own Suspend,
    ///         when the device is suspended.
    void await_resume();
    /// @brief  Makes the EHCI driver report Resume once the port leaves the suspend state.
    void track_suspend();
    /// @brief  Takes the current VBUS state, where the driver reports only its edges.
    void sync_vbus_state();

    void set_address_early();
    void set_address_timely();

    bool ep_init(usb::endpoint::address addr, usb::endpoint::type type, uint16_t mps,
                 uint8_t interval);
    void control_ep_open();
    void control_ep_stall();

    void init(const usb::speeds& speeds) override;
    void deinit() override;
    bool set_attached(bool attached) override;
    [[nodiscard]] atomic_state begin_atomic() const override;
    void end_atomic(atomic_state was_enabled) const override;

    usb::result signal_remote_wakeup() override;

    [[nodiscard]] usb::speed speed() const override;

    [[nodiscard]] bool ep_enable(const usb::standard::descriptor::endpoint& desc) override;
    usb::result ep_disable(usb::endpoint::address addr) override;
    usb::result ep_enqueue(const usb::df::transfer& xfer) override;
    usb::result ep_dequeue(usb::endpoint::address addr) override;
    usb::result ep_halt(usb::endpoint::address addr, bool stall) override;

    [[nodiscard]] bool ep_is_stalled(usb::df::ep_handle eph) const override;

#if C2USB_HAS_NXP_HIGH_SPEED
    bool setup_test_mode(uint8_t mode_selector) override;
#endif
    void control_complete(const message& msg, bool success) override;

    /// @brief  Whether the controller is a KHCI, which doesn't report the status OUT stage of
    ///         a control read. Constant unless KHCI is built in along with other controllers.
    // NOLINTNEXTLINE(readability-convert-member-functions-to-static): see above
    [[nodiscard]] constexpr bool is_khci() const
    {
#if not C2USB_HAS_NXP_KHCI
        return false;
#elif not(C2USB_HAS_NXP_EHCI or C2USB_HAS_NXP_LPCIP3511 or C2USB_HAS_NXP_DWC3)
        return true;
#else
        static_assert((kUSB_ControllerKhci0 == 0) and (kUSB_ControllerKhci1 == 1),
                      "is_khci() relies on the KHCI indexes coming first");
        // the KHCI indexes come first, from 0
        return index_ <= static_cast<int>(kUSB_ControllerKhci1);
#endif
    }

    /// @brief  Whether the controller is an EHCI, whose driver reports Resume only after the
    ///         suspend flag is set. Constant unless EHCI is built in along with other controllers.
    // NOLINTNEXTLINE(readability-convert-member-functions-to-static): see above
    [[nodiscard]] constexpr bool is_ehci() const
    {
#if not C2USB_HAS_NXP_EHCI
        return false;
#elif not(C2USB_HAS_NXP_KHCI or C2USB_HAS_NXP_LPCIP3511 or C2USB_HAS_NXP_DWC3)
        return true;
#else
        return (index_ == static_cast<int>(kUSB_ControllerEhci0)) or
               (index_ == static_cast<int>(kUSB_ControllerEhci1));
#endif
    }
};

} // namespace usb::df::nxp
