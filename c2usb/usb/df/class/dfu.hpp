// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "usb/class/dfu.hpp"
#include "usb/df/function.hpp"

namespace usb::df::dfu
{
class runtime_function : public df::named_function
{
  public:
    [[nodiscard]] df::config::elements<1> config_entry()
    {
        return config::to_elements({df::config::interface{*this}});
    }

    /// @brief  Create a new DFU runtime function instance.
    ///         The device advertises bitWillDetach: on DFU_DETACH it has to leave the bus
    ///         by itself and come back in DFU mode, the host doesn't reset it.
    /// @param  name: the name of the DFU runtime function instance.
    /// @param  detach_cbk: called once the host has completed a DFU_DETACH request.
    ///         The application shall then detach and re-enumerate in DFU mode,
    ///         e.g. by rebooting into the bootloader.
    constexpr runtime_function(const char_t* name, void (*detach_cbk)())
        : df::named_function(name), detach_cbk_(detach_cbk)
    {}

    void get_msos2_subset(const config::interface& iface, uint8_t iface_index,
                          df::buffer& buffer) const override;

  private:
    void (*detach_cbk_)();
    usb::dfu::state state_{usb::dfu::state::APP_IDLE};

    void describe_config(const config::interface& iface, uint8_t if_index,
                         df::buffer& buffer) const override;

    void enable([[maybe_unused]] const config::interface& iface,
                [[maybe_unused]] uint8_t alt_sel) override
    {
        state_ = usb::dfu::state::APP_IDLE;
    }
    void control_request(message& msg, const config::interface& iface) override;
    void control_complete(const message& msg, bool success) override;
};

} // namespace usb::df::dfu
