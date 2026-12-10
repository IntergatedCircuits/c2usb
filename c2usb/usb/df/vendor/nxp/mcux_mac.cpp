// SPDX-License-Identifier: MPL-2.0
#include "usb/df/vendor/nxp/mcux_mac.hpp"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include "c2usb.hpp"
#include "usb/base.hpp"
#include "usb/df/config.hpp"
#include "usb/df/message.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
#include "usb/speeds.hpp"
#include <system_error>
#include <usb.h>
#include <usb_device.h>
#include <usb_device_config.h>
#include <usb_device_dci.h>
#if C2USB_HAS_NXP_DWC3
#include <usb_device_dwc3.h>
#endif
#if C2USB_HAS_NXP_EHCI
#include <usb_device_ehci.h>
#endif
#if C2USB_HAS_NXP_KHCI
#include <fsl_device_registers.h>
#include <usb_device_khci.h>
#endif
#if C2USB_HAS_NXP_LPCIP3511
#include <usb_device_lpcip3511.h>
#endif

namespace usb::df::nxp
{
struct controller_interface : public ::_usb_device_controller_interface_struct
{
    void (*isr)(void* param);

    template <typename T = void>
    usb_status_t device_control(void* handle, usb_device_control_type_t type,
                                T* param = nullptr) const
    {
        return deviceControl(handle, type, static_cast<void*>(param));
    }
};

#if C2USB_HAS_NXP_DWC3
mcux_mac mcux_mac::dwc3(const std::span<uint8_t>& control_buffer)
{
    static const controller_interface dwc3_mac_interface = {
        {
            .deviceInit = USB_DeviceDwc3Init,
            .deviceDeinit = USB_DeviceDwc3Deinit,
            .deviceSend = USB_DeviceDwc3Send,
            .deviceRecv = USB_DeviceDwc3Recv,
            .deviceCancel = USB_DeviceDwc3Cancel,
            .deviceControl = USB_DeviceDwc3Control,
        },
        USB_DeviceDwc3IsrFunction,
    };
    return {kUSB_ControllerDwc30, dwc3_mac_interface, control_buffer};
}
#endif // C2USB_HAS_NXP_DWC3
#if C2USB_HAS_NXP_EHCI

mcux_mac mcux_mac::ehci(const std::span<uint8_t>& control_buffer)
{
    static const controller_interface ehci_mac_interface = {
        {
            .deviceInit = USB_DeviceEhciInit,
            .deviceDeinit = USB_DeviceEhciDeinit,
            .deviceSend = USB_DeviceEhciSend,
            .deviceRecv = USB_DeviceEhciRecv,
            .deviceCancel = USB_DeviceEhciCancel,
            .deviceControl = USB_DeviceEhciControl,
        },
        USB_DeviceEhciIsrFunction,
    };
    return {kUSB_ControllerEhci0, ehci_mac_interface, control_buffer};
}
#endif // C2USB_HAS_NXP_EHCI
#if C2USB_HAS_NXP_KHCI
mcux_mac mcux_mac::khci(const std::span<uint8_t>& control_buffer)
{
    static const controller_interface khci_mac_interface = {
        {
            .deviceInit = USB_DeviceKhciInit,
            .deviceDeinit = USB_DeviceKhciDeinit,
            .deviceSend = USB_DeviceKhciSend,
            .deviceRecv = USB_DeviceKhciRecv,
            .deviceCancel = USB_DeviceKhciCancel,
            .deviceControl = USB_DeviceKhciControl,
        },
        USB_DeviceKhciIsrFunction,
    };

    // allow USB controller to read from Flash
#ifdef FMC_PFAPR_M3AP_SHIFT
    // NOLINTNEXTLINE(performance-no-int-to-ptr): the SDK's peripheral register access
    FMC->PFAPR |= FMC_PFAPR_M3AP(1U);
#endif
#ifdef FMC_PFAPR_M4AP_SHIFT
    // NOLINTNEXTLINE(performance-no-int-to-ptr): the SDK's peripheral register access
    FMC->PFAPR |= FMC_PFAPR_M4AP(1U);
#endif
    return {kUSB_ControllerKhci0, khci_mac_interface, control_buffer};
}
#endif // C2USB_HAS_NXP_KHCI
#if C2USB_HAS_NXP_LPCIP3511
mcux_mac mcux_mac::lpcip3511(const std::span<uint8_t>& control_buffer, usb::speed speed)
{
    static const controller_interface lpcip3511_mac_interface = {
        {
            .deviceInit = USB_DeviceLpc3511IpInit,
            .deviceDeinit = USB_DeviceLpc3511IpDeinit,
            .deviceSend = USB_DeviceLpc3511IpSend,
            .deviceRecv = USB_DeviceLpc3511IpRecv,
            .deviceCancel = USB_DeviceLpc3511IpCancel,
            .deviceControl = USB_DeviceLpc3511IpControl,
        },
        USB_DeviceLpcIp3511IsrFunction,
    };
    return {(speed == usb::speed::HIGH) ? kUSB_ControllerLpcIp3511Hs0 : kUSB_ControllerLpcIp3511Fs0,
            lpcip3511_mac_interface, control_buffer};
}
#endif // C2USB_HAS_NXP_LPCIP3511

static IRQn_Type usb_irqn(int index)
{
    static constexpr IRQn_Type usb_irqs[] =
#ifdef USBHS_IRQS
        USBHS_IRQS;
#else
        USB_IRQS;
#endif
    return usb_irqs[static_cast<unsigned>(index) & 1U];
}

#if CONFIG_C2USB_MCUX_USB_COEXISTENCE
// patch usb_device_dci.c: USB_DeviceNotificationTrigger -> _USB_DeviceNotificationTrigger
// NOLINTNEXTLINE(bugprone-reserved-identifier,readability-identifier-naming): the patched SDK's
extern "C" usb_status_t _USB_DeviceNotificationTrigger(void* handle, void* msg);
#endif

static constexpr c2usb::result to_result(usb_status_t status)
{
    switch (status)
    {
    case kStatus_USB_Success:
        return c2usb::result::ok;
    case kStatus_USB_Error:
        return std::errc::io_error;
    case kStatus_USB_Busy:
        return std::errc::device_or_resource_busy;
    case kStatus_USB_InvalidHandle:
        return std::errc::no_such_device;
    case kStatus_USB_ControllerNotFound:
        return std::errc::no_such_device_or_address;
    case kStatus_USB_InvalidParameter:
        return std::errc::invalid_argument;
    case kStatus_USB_InvalidRequest:
        return std::errc::operation_not_supported;
    default:
        return std::errc::function_not_supported;
    }
}

void mcux_mac::init([[maybe_unused]] const speeds& speeds)
{
#if CONFIG_C2USB_MCUX_USB_COEXISTENCE
    notification_routing = true;
#endif
    [[maybe_unused]] auto status = driver_.deviceInit(index_, this, &handle_);
    assert(status == kStatus_USB_Success);
    // the drivers initialize the controller stopped
    running_ = false;
    sync_vbus_state();

    EnableIRQ(usb_irqn(index_));
}

inline void mcux_mac::sync_vbus_state()
{
#if C2USB_HAS_NXP_EHCI and USB_DEVICE_CONFIG_DETACH_ENABLE
    if (not is_ehci())
    {
        return;
    }
    // The EHCI driver reports Attach and Detach on VBUS edges, and at initialization only with
    // charger detection, so the current VBUS state is taken here (before the USB IRQ is
    // enabled, so no edge is processed meanwhile).
    const auto* state = static_cast<const usb_device_ehci_state_struct_t*>(handle());
    const bool vbus = (state->registerBase->OTGSC & USBHS_OTGSC_BSV_MASK) != 0U;
    if (vbus and (power_state() == power::state::L3_OFF))
    {
        set_power_state(power::state::L2_SUSPEND);
    }
    else if (not vbus and (power_state() != power::state::L3_OFF))
    {
        set_power_state(power::state::L3_OFF);
    }
#endif
}

void mcux_mac::deinit()
{
    stop();
    DisableIRQ(usb_irqn(index_));
    // In case the ISR couldn't run since stop(), as another thread had the USB IRQ masked.
    // No other thread may use a device that's being destroyed.
    apply_attachment();

    [[maybe_unused]] auto status = driver_.deviceDeinit(handle());
    assert(status == kStatus_USB_Success);
}

bool mcux_mac::set_attached(bool attached)
{
    // The ISR can't run while the caller masks it, and a callback that closes would deconfigure
    // re-entrantly. See device::close().
    assert((__get_IPSR() == 0U) and (__get_PRIMASK() == 0U));
    // The controller is started and stopped in the USB ISR, along with the deconfiguration and
    // the callbacks it causes, so that every callback stays in the ISR, and the endpoints are
    // closed only there (see ep_transfer()). Every ISR run applies active(), which the caller
    // has already published, so it's only triggered here.
    NVIC_SetPendingIRQ(usb_irqn(index_));
    // The ISR has run by now, unless another thread is in an endpoint call that masks the USB
    // IRQ: then it runs when that call unmasks it. Waiting for it here could deadlock, if that
    // thread has a lower priority.
    __DSB();
    __ISB();
    return attached;
}

void mcux_mac::apply_attachment()
{
    const bool attach = active();
    if (attach == running_)
    {
        // no change since the last ISR run, or close() and open() both before it could run
        return;
    }
    if (attach)
    {
        // A new connection starts in the default state: address 0, and no endpoint enabled
        // until the host resets the device. This also clears the KHCI driver's reset flag,
        // which a reset ignored while stopped (see process_bus_reset()) leaves set, and which
        // makes the driver refuse every transfer.
        driver_.device_control(handle(), kUSB_DeviceControlSetDefaultStatus);
    }
    [[maybe_unused]] auto status =
        driver_.device_control(handle(), attach ? kUSB_DeviceControlRun : kUSB_DeviceControlStop);
    assert(status == kStatus_USB_Success);
    running_ = attach;
    if (attach)
    {
        // The host resets the device once it sees the pull-up. Until then, the device stays
        // suspended, unless the bus is active.
        await_resume();
        return;
    }
    // Without the pull-up the host sees a disconnect, and forgets the device. The controllers
    // don't report this, so the device is deconfigured here: the functions are deinitialized,
    // and the drivers report the cancellation of their transfers synchronously.
    detached();
    // a detached device is suspended (unless it's unpowered)
    if (power_state() != power::state::L3_OFF)
    {
        set_power_state(power::state::L2_SUSPEND);
    }
}

inline void mcux_mac::await_resume()
{
#if C2USB_HAS_NXP_KHCI
    if (not is_khci() or (power_state() != power::state::L2_SUSPEND))
    {
        return;
    }
    // The KHCI driver reports Resume only after its own Suspend: it enables the resume
    // interrupt in the suspend interrupt, and its default state enables the suspend interrupt
    // only. A device that becomes suspended otherwise (detached, or just started) wouldn't
    // notice a bus that is active from the start (the host didn't see a short detach), so
    // the controller is put in the state of the driver's suspend interrupt handler.
    static USB_Type* const bases[] = USB_BASE_PTRS;
    USB_Type* const base = bases[static_cast<unsigned>(index_)];
    base->INTEN |= USB_INTEN_RESUMEEN_MASK;
    base->USBTRC0 |= USB_USBTRC0_USBRESMEN_MASK;
    base->USBCTRL |= USB_USBCTRL_SUSP_MASK;
    base->INTEN &= static_cast<uint8_t>(~USB_INTEN_SLEEPEN_MASK);
    // the driver clears these by writing the same masks
    base->ISTAT = USB_INTEN_SLEEPEN_MASK;
    base->ISTAT = USB_INTEN_RESUMEEN_MASK;
#endif
}

inline void mcux_mac::track_suspend()
{
#if C2USB_HAS_NXP_EHCI
    if (not is_ehci())
    {
        return;
    }
    // The EHCI driver reports Resume only after kUSB_DeviceControlSuspend, which powers down
    // the PHY for the application's low power mode, and leaves powering it up again to the
    // application. The mcux_mac keeps the PHY running, as on the other controllers, and only
    // sets the flag that makes the driver report the port leaving suspend.
    static_cast<usb_device_ehci_state_struct_t*>(handle())->isSuspending = 1U;
#endif
}

usb::result mcux_mac::signal_remote_wakeup()
{
    return to_result(driver_.device_control(handle(), kUSB_DeviceControlResume));
}

inline void mcux_mac::set_address_early()
{
    [[maybe_unused]] auto status = driver_.device_control(
        handle(), kUSB_DeviceControlPreSetDeviceAddress, &request().wValue.low_byte());
    // status may be error if the device doesn't support early address setting
}

inline void mcux_mac::set_address_timely()
{
    [[maybe_unused]] auto status = driver_.device_control(
        handle(), kUSB_DeviceControlSetDeviceAddress, &request().wValue.low_byte());
    assert(status == kStatus_USB_Success);
}

usb::speed mcux_mac::speed() const
{
    uint8_t sp{};
    driver_.device_control(handle(), kUSB_DeviceControlGetSpeed, &sp);
    switch (sp)
    {
    case USB_SPEED_LOW:
        return usb::speed::LOW;
    case USB_SPEED_HIGH:
        return usb::speed::HIGH;
        // case USB_SPEED_SUPER:
    case USB_SPEED_FULL:
    default:
        return usb::speed::FULL;
    }
}

void mcux_mac::control_ep_open()
{
    auto mps = control_ep_max_packet_size(speed());
    ep_init(endpoint::address::control_out(), usb::endpoint::type::CONTROL, mps, 0);
    ep_init(endpoint::address::control_in(), usb::endpoint::type::CONTROL, mps, 0);
}

void mcux_mac::control_ep_stall()
{
    auto addr = endpoint::address::control_out();
    [[maybe_unused]] auto status =
        driver_.device_control(handle(), kUSB_DeviceControlEndpointStall, &addr);
    assert(status == kStatus_USB_Success);
}

bool mcux_mac::ep_init(usb::endpoint::address addr, usb::endpoint::type type, uint16_t mps,
                       uint8_t interval)
{
    usb_device_endpoint_init_struct_t ep_init{};
    ep_init.zlt = (type == usb::endpoint::type::CONTROL) ? 1U : 0U;
    ep_init.transferType = static_cast<uint8_t>(type);
    ep_init.interval = interval;
    ep_init.endpointAddress = addr;
    ep_init.maxPacketSize = mps;
    return driver_.device_control(handle(), kUSB_DeviceControlEndpointInit, &ep_init) ==
           kStatus_USB_Success;
}

usb::df::ep_handle mcux_mac::ep_open(const config::endpoint& ep)
{
    if (not ep_init(ep.address(), ep.type(), ep.max_packet_size(), ep.interval()))
    {
        return {};
    }
    // opened last, so that a sender sees the endpoint open only when it is
    open_flags_.test_and_set(ep.address());
    return ep_config_to_handle(ep);
}

bool mcux_mac::mask_usb_irq() const
{
    // The previous state is restored, as deinit() keeps the IRQ disabled. (Endpoint calls from
    // ISRs with a higher priority than the USB IRQ aren't supported: they could preempt a close.)
    const auto irqn = usb_irqn(index_);
    const bool was_enabled = NVIC_GetEnableIRQ(irqn) != 0U;
    DisableIRQ(irqn);
    return was_enabled;
}

void mcux_mac::restore_usb_irq(bool was_enabled) const
{
    if (was_enabled)
    {
        EnableIRQ(usb_irqn(index_));
    }
}

usb::result mcux_mac::ep_transfer(const transfer& xfer, usb::direction dir)
{
    auto addr = ep_handle_to_address(xfer.endpoint());
    assert(addr.direction() == dir);

    if (busy_flags_.test_and_set(addr))
    {
        return usb::result::device_or_resource_busy;
    }

    // The checks and the submission must not interleave with an endpoint close or a
    // configuration change, which run in the MAC context: the USB ISR.
    // The KHCI and IP3511 drivers don't reject a transfer on a closed endpoint: it would be
    // primed, and sent once the endpoint is reopened. So the USB IRQ is masked meanwhile.
    const bool irq_enabled = mask_usb_irq();
    usb::result result = usb::result::connection_reset;
    if (not open_flags_.test(addr) or not ep_handle_current(xfer.endpoint()))
    {
        // the endpoint is closed or closing (e.g. called from the cancellation callback of
        // ep_close()), or the handle belongs to a previous configuration
        busy_flags_.clear(addr);
    }
    else
    {
        result = to_result((dir == direction::IN)
                               ? driver_.deviceSend(handle(), addr, xfer.data(), xfer.size())
                               : driver_.deviceRecv(handle(), addr, xfer.data(), xfer.size()));
        if (result != c2usb::result::ok)
        {
            busy_flags_.clear(addr);
        }
    }
    restore_usb_irq(irq_enabled);
    return result;
}

usb::result mcux_mac::ep_send(const transfer& xfer)
{
    return ep_transfer(xfer, direction::IN);
}

usb::result mcux_mac::ep_receive(const transfer& xfer)
{
    return ep_transfer(xfer, direction::OUT);
}

usb::result mcux_mac::ep_cancel(ep_handle eph)
{
    auto addr = ep_handle_to_address(eph);
    // The generation check and the cancellation must not interleave with a configuration
    // change in the USB ISR. The drivers report the cancellation synchronously, so the
    // function's callback runs here, with the USB IRQ masked: it can't interleave with the
    // function's callbacks in the ISR either.
    const bool irq_enabled = mask_usb_irq();
    usb::result result = usb::result::connection_reset;
    if (ep_handle_current(eph))
    {
        result = to_result(driver_.deviceCancel(handle(), addr));
    }
    restore_usb_irq(irq_enabled);
    return result;
}

usb::result mcux_mac::ep_close(ep_handle& eph)
{
    auto addr = ep_handle_to_address(eph);
    if (not open_flags_.test(addr))
    {
        // called again from the cancellation callback
        return usb::result::ok;
    }
    // No new transfer can be started from here on, not even in the cancellation callback.
    open_flags_.clear(addr);
    // The deinit cancels the pending transfer, and reports it synchronously (also clearing the
    // busy flag). The handle is cleared only after it, so the function can tell which endpoint
    // the cancellation belongs to.
    auto result =
        to_result(driver_.device_control(handle(), kUSB_DeviceControlEndpointDeinit, &addr));
    eph = {};
    return result;
}

bool mcux_mac::ep_is_stalled(ep_handle eph) const
{
    usb_device_endpoint_status_struct_t ep_status{};
    ep_status.endpointAddress = ep_handle_to_address(eph);
    [[maybe_unused]] auto status =
        driver_.device_control(handle(), kUSB_DeviceControlGetEndpointStatus, &ep_status);
    assert(status == kStatus_USB_Success);
    return ep_status.endpointStatus == kUSB_DeviceEndpointStateStalled;
}

usb::result mcux_mac::ep_change_stall(ep_handle eph, bool stall)
{
    auto addr = ep_handle_to_address(eph);
    // as in ep_cancel(): stalling cancels the pending transfer, and reports it synchronously
    const bool irq_enabled = mask_usb_irq();
    usb::result result = usb::result::connection_reset;
    if (ep_handle_current(eph))
    {
        auto status = driver_.device_control(
            handle(), stall ? kUSB_DeviceControlEndpointStall : kUSB_DeviceControlEndpointUnstall,
            &addr);
        result = (status == kStatus_USB_Success) ? usb::result::ok : usb::result::not_connected;
    }
    restore_usb_irq(irq_enabled);
    return result;
}

#if C2USB_HAS_NXP_HIGH_SPEED
bool mcux_mac::setup_test_mode([[maybe_unused]] uint8_t mode_selector)
{
    // the drivers of the high-speed controllers support the test modes
    return true;
}
#endif

void mcux_mac::control_complete([[maybe_unused]] const message& msg, bool success)
{
    // SET_ADDRESS and TEST_MODE take effect after their status stage
    if (not success)
    {
        return;
    }
    if (is_set_address_message())
    {
        set_address_timely();
    }
#if C2USB_HAS_NXP_HIGH_SPEED
    else if (is_test_mode_message()) [[unlikely]]
    {
        // the test selector is the high byte of wIndex
        [[maybe_unused]] auto status = driver_.device_control(
            handle(), kUSB_DeviceControlSetTestMode, &request().wIndex.high_byte());
    }
#endif
}

inline void mcux_mac::process_ep_notification(const _usb_device_callback_message_struct& message)
{
    const endpoint::address addr{static_cast<uint8_t>(message.code)};
    const bool cancelled = (message.length == USB_CANCELLED_TRANSFER_LENGTH);
    if (not addr.valid())
    {
        // wrong mapping
        return;
    }
    if (addr.number() == 0)
    {
        // A control transfer is cancelled at bus reset: react to the reset signal only.
        // While stopped (e.g. a SETUP received before the stop), no request reaches the device.
        if (not cancelled and running_)
        {
            process_control_notification(addr, message);
        }
        return;
    }

    busy_flags_.clear(addr);
    if (not configured()) [[unlikely]]
    {
        // Defensive: no sequence is known to cause it. The cancellations of the
        // deconfiguration arrive before it, while the functions are deinitialized.
        return;
    }
    // No transfer outlives the configuration it was submitted in, so the current handle is
    // the one it was submitted with: ep_transfer() checks and submits with the USB IRQ
    // masked, so an endpoint close can't come in between; and the close (deinit) reports
    // the cancellation synchronously, before set_config() changes the generation.
    // This relies on endpoints being closed only in the USB ISR, and on no endpoint calls
    // from ISRs with a higher priority than the USB IRQ.
    ep_transfer_complete(addr, transfer(message.buffer, cancelled ? 0 : message.length,
                                        not cancelled, ep_address_to_handle(addr)));
}

void mcux_mac::process_control_notification(endpoint::address addr,
                                            const _usb_device_callback_message_struct& message)
{
    transfer xfer{};
    direction dir{};
    if (message.isSetup)
    {
        if ((message.buffer == nullptr) or (message.length != sizeof(request())))
        {
            return control_ep_stall();
        }
        std::memcpy(&request(), message.buffer, sizeof(request()));
        xfer = control_ep_setup();
        if (xfer.stalled())
        {
            return control_ep_stall();
        }
        if (is_set_address_message()) [[unlikely]]
        {
            set_address_early();
        }
        // a control read's reply may be empty, it's still a (zero-length) data stage
        dir = (request().wLength == 0) ? direction::IN : request().direction();
    }
    else if (is_control_data_stage(addr.direction()))
    {
        // the drivers report a 0-length data stage like the status stage,
        // they're told apart by the direction: the status stage is the opposite one
        if (!control_ep_data(addr.direction(), transfer(message.buffer, message.length)))
        {
            return control_ep_stall();
        }
        dir = opposite_direction(addr.direction());
    }
    else
    {
        // the status stage, or a stale completion, which is ignored
        control_ep_status();
        return;
    }

    // prepare CTRL EP for next transfer
    if (dir == direction::IN)
    {
        [[maybe_unused]] auto status =
            driver_.deviceSend(handle(), endpoint::address::control_in(), xfer.data(), xfer.size());
        assert(status == kStatus_USB_Success);
        return;
    }
    [[maybe_unused]] auto status =
        driver_.deviceRecv(handle(), endpoint::address::control_out(), xfer.data(), xfer.size());
    // KHCI reports an error for priming the status OUT stage, although it did
    assert((status == kStatus_USB_Success) or (xfer.size() == 0));
    if ((xfer.size() == 0) and is_khci()) [[unlikely]]
    {
        // KHCI doesn't report the status OUT stage, the transfer ends with the data IN
        control_ep_status();
    }
}

void mcux_mac::handle_irq()
{
    // before the driver's ISR, so that its notifications find the controller as active() says
    apply_attachment();
    void* device_handle =
        reinterpret_cast<char*>(&handle_) - offsetof(usb_device_struct_t, controllerHandle);
    driver_.isr(device_handle);
}

void mcux_mac::process_bus_reset()
{
    // Ignored while the controller is stopped: the host holds the bus at SE0, which KHCI may
    // report as a reset.
    if (not running_)
    {
        return;
    }
    // Processed while unpowered too: only KHCI and IP3511 report Attach, and only on a VBUS
    // edge, so a device that boots with VBUS present is powered by the reset. (Without the
    // Attach and Detach notifications the device starts powered, see initial_power_state().)
    if (power_state() == power::state::L3_OFF)
    {
        // L3_OFF -> L2_SUSPEND -> L0_ON, as a VBUS arrival followed by a reset
        set_power_state(power::state::L2_SUSPEND);
    }
    driver_.device_control(handle(), kUSB_DeviceControlSetDefaultStatus);
    bus_reset();
    control_ep_open();
}

inline void mcux_mac::process_bus_state([[maybe_unused]] uint8_t code)
{
    // Ignored while the controller is stopped, and while unpowered, as there's no transition
    // out of L3_OFF for them.
    if (not running_ or (power_state() == power::state::L3_OFF))
    {
        return;
    }
    switch (code)
    {
#if (defined(USB_DEVICE_CONFIG_LOW_POWER_MODE) && (USB_DEVICE_CONFIG_LOW_POWER_MODE > 0U))
    case kUSB_DeviceNotifySuspend:
        track_suspend();
        set_power_state(power::state::L2_SUSPEND);
        break;
    case kUSB_DeviceNotifyResume:
        set_power_state(power::state::L0_ON);
        break;
#if (defined(USB_DEVICE_CONFIG_LPM_L1) && (USB_DEVICE_CONFIG_LPM_L1 > 0U))
    case kUSB_DeviceNotifyLPMSleep:
        set_power_state(power::state::L1_SLEEP);
        break;
#endif
#endif
#if (defined(USB_DEVICE_CONFIG_SOF_NOTIFICATIONS) && (USB_DEVICE_CONFIG_SOF_NOTIFICATIONS > 0U))
    case kUSB_DeviceNotifySOF:
        sof_trigger();
        break;
#endif
    default:
        break;
    }
}

void mcux_mac::process_notification(const _usb_device_callback_message_struct& message)
{
    switch (message.code)
    {
    case kUSB_DeviceNotifyBusReset:
        process_bus_reset();
        break;

#if (defined(USB_DEVICE_CONFIG_LOW_POWER_MODE) && (USB_DEVICE_CONFIG_LOW_POWER_MODE > 0U))
    case kUSB_DeviceNotifySuspend:
    case kUSB_DeviceNotifyResume:
#if (defined(USB_DEVICE_CONFIG_LPM_L1) && (USB_DEVICE_CONFIG_LPM_L1 > 0U))
    case kUSB_DeviceNotifyLPMSleep:
#endif
#endif
#if (defined(USB_DEVICE_CONFIG_SOF_NOTIFICATIONS) && (USB_DEVICE_CONFIG_SOF_NOTIFICATIONS > 0U))
    case kUSB_DeviceNotifySOF:
#endif
        process_bus_state(message.code);
        break;

        // Attach and Detach follow VBUS, they're processed while the controller is stopped too
#if USB_DEVICE_CONFIG_DETACH_ENABLE
    case kUSB_DeviceNotifyDetach:
        set_power_state(power::state::L3_OFF);
        break;
    case kUSB_DeviceNotifyAttach:
        set_power_state(power::state::L2_SUSPEND);
        break;
#endif
#if (defined(USB_DEVICE_CONFIG_CHARGER_DETECT) && (USB_DEVICE_CONFIG_CHARGER_DETECT > 0U))
    case kUSB_DeviceNotifyDcdDetectFinished:
        break;
#endif
#if (defined(USB_DEVICE_CONFIG_ERROR_HANDLING) && (USB_DEVICE_CONFIG_ERROR_HANDLING > 0U))
    case kUSB_DeviceNotifyError:
        break;
#endif
#if ((USB_STACK_VERSION_MAJOR << 16U) | (USB_STACK_VERSION_MINOR << 8U) |                         \
     USB_STACK_VERSION_BUGFIX) >= 0x020C02U
    // since USB stack 2.12.2 (Zephyr's hal_nxp may have an older one)
    case kUSB_DeviceNotifyNoop:
        break;
#endif
    default:
        process_ep_notification(message);
        break;
    }
}

// NOLINTNEXTLINE(readability-identifier-naming): replaces the SDK's function
extern "C" usb_status_t USB_DeviceNotificationTrigger(void* handle, void* msg)
{
    assert(msg != nullptr);
    if (handle == nullptr)
    {
        return kStatus_USB_InvalidHandle;
    }
#if CONFIG_C2USB_MCUX_USB_COEXISTENCE
    if (not mcux_mac::notification_routing)
    {
        return _USB_DeviceNotificationTrigger(handle, msg);
    }
#endif
    auto* mac = reinterpret_cast<mcux_mac*>(handle);
    mac->process_notification(*reinterpret_cast<const _usb_device_callback_message_struct*>(msg));
    return kStatus_USB_Success;
}

} // namespace usb::df::nxp
