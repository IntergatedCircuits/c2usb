// SPDX-License-Identifier: MPL-2.0
#include "usb/df/class/dfu.hpp"
#include <cassert>
#include <cstdint>
#include "usb/class/dfu.hpp"
#include "usb/df/config.hpp"
#include "usb/df/message.hpp"
#include "usb/df/vendor/microsoft/os_extension.hpp"
#include "usb/standard/descriptors.hpp"

using namespace usb::dfu;

namespace usb::df::dfu
{

void runtime_function::describe_config([[maybe_unused]] const config::interface& iface,
                                       uint8_t if_index, df::buffer& buffer) const
{
    auto* iface_desc = buffer.allocate<standard::descriptor::interface>();

    iface_desc->bInterfaceNumber = if_index;
    iface_desc->bInterfaceClass = CLASS_CODE;
    iface_desc->bInterfaceSubClass = SUBCLASS_CODE;
    iface_desc->bInterfaceProtocol = static_cast<uint8_t>(mode::RUNTIME);
    iface_desc->iInterface = name_istring();

    auto* dfu_desc = buffer.allocate<usb::dfu::descriptor::functional>();
    dfu_desc->bmAttributes.will_detach = true;
    // the host doesn't wait for a reset after DETACH, so no timeout applies
    dfu_desc->wDetachTimeOut = 0;
    // dfu_desc->wTransferSize = 0;
}

void runtime_function::get_msos2_subset([[maybe_unused]] const config::interface& iface,
                                        uint8_t iface_index, df::buffer& buffer) const
{
    usb::df::microsoft::descriptors::msos2_function_compatible_id("WINUSB", iface_index, buffer);
}

void runtime_function::control_request(message& msg,
                                       [[maybe_unused]] const config::interface& iface)
{
    using namespace usb::dfu::control;
    switch (msg.request())
    {
    case DETACH:
        if (state_ != usb::dfu::state::APP_IDLE)
        {
            return msg.reject();
        }
        state_ = usb::dfu::state::APP_DETACH;
        // the application is told once the host has the reply, as it may detach right away
        msg.notify_completion(*this);
        return msg.confirm();

    case GETSTATUS:
        msg.buffer().append(
            status{.bStatus = error::NONE, .bwPollTimeout = 0, .bState = state_, .iString = 0});
        return msg.send_buffer();

    case GETSTATE:
        return msg.send_value(state_);

    default:
        return msg.reject();
    }
}

void runtime_function::control_complete(const message& msg, bool success)
{
    using namespace usb::dfu::control;
    if (msg.request() != DETACH)
    {
        return;
    }
    if (not success)
    {
        // the host doesn't know whether the request succeeded, let it retry
        state_ = usb::dfu::state::APP_IDLE;
        return;
    }
    assert(detach_cbk_ != nullptr);
    detach_cbk_();
}

} // namespace usb::df::dfu
