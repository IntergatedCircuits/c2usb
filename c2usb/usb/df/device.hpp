// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "usb/df/mac.hpp"
#include "usb/df/vendor/extension.hpp"
#include "usb/product_info.hpp"
#include <etl/delegate.h>
#include <magic_enum/magic_enum.hpp>
#include <magic_enum/magic_enum_bitwise.hpp>

namespace usb::df
{
/// @brief  The language_id_provider allows customization of the string descriptors
///         by allowing template specialization depending on char_t type.
/// @tparam T device class uses this template class with char_t type.
template <typename T>
struct language_id_provider
{
    static constexpr size_t SIZE = 1;
    static const descriptor_header& descriptor()
    {
        using namespace standard::descriptor;
        C2USB_USB_TRANSFER_ALIGN(constexpr static language_id<SIZE>,
                                 lang_id_desc){// The default Unicode language ID is en-US
                                               0x0409};
        return lang_id_desc;
    }
};

/// @brief  The device is the non-template base class for @ref device_instance.
class device : public polymorphic
{
  public:
    [[nodiscard]] bool configured() const { return mac_.configured(); }
    [[nodiscard]] usb::speed bus_speed() const { return mac_.speed(); }

    void set_power_source(usb::power::source src) { mac_.set_power_source(src); }
    [[nodiscard]] auto power_source() const
    {
        return static_cast<usb::power::source>(static_cast<bool>(mac_.std_status().self_powered));
    }
    [[nodiscard]] uint32_t granted_bus_current_uA() const { return mac_.granted_bus_current_uA(); }
    [[nodiscard]] bool allows_remote_wakeup() const { return mac_.std_status().remote_wakeup; }
    [[nodiscard]] auto power_state() const { return mac_.power_state(); }
    [[nodiscard]] const config::power* power_config() const;
    auto remote_wakeup() { return mac_.remote_wakeup(); }

    enum class event : uint8_t
    {
        NONE = 0,
        POWER_STATE_CHANGE = 1,
        CONFIGURATION_CHANGE = 2,
    };
    MAGIC_ENUM_DEFINE_FRIEND_BITWISE_OPERATORS(event);
    /// @brief  Notifies the application of power state and configuration changes.
    ///         Called from the MAC context (the c2usb thread on Zephyr, the USB ISR on MCUX).
    ///         It's set at construction, so it receives every event from the first one on.
    ///         A delegate bound to a lambda only stores a pointer to it, so the lambda object
    ///         must outlive the device: use create<free_function>(), or a static lambda.
    using power_event_delegate = etl::delegate<void(device&, event)>;

    [[nodiscard]] virtual config::view_list configs_by_speed(usb::speed speed) const = 0;

    [[nodiscard]] static constexpr version usb_spec_version() { return {"2.0.1"}; }
    [[nodiscard]] usb::speeds speeds() const { return speeds_; }

    /// @brief  Attaches the device to the bus.
    /// @remark open() and close() (and the destructor, which closes) must be called from
    ///         application threads only, not from callbacks or ISRs, and not concurrently.
    ///         The timing depends on the MAC:
    ///         - Zephyr UDC MAC: attaches asynchronously, in the c2usb thread, when the device
    ///           is powered. If the UDC driver can detect VBUS, and
    ///           CONFIG_C2USB_UDC_MAC_INITIAL_POWER_OFF is set, it starts unpowered and waits for
    ///           VBUS to be reported. Otherwise VBUS is assumed to be present, and it attaches in
    ///           the next pass. A driver that detects VBUS keeps it detached after a VBUS removal
    ///           until VBUS is reported again.
    ///         - MCUX MAC: attaches in the USB ISR, which the call triggers. It runs before
    ///           returning, unless another thread is in an endpoint call meanwhile (which masks
    ///           the USB IRQ), then right after that call.
    void open() { mac_.start(); }
    /// @brief  Detaches the device from the bus.
    /// @remark See open() for the calling rules. The behavior depends on the MAC:
    ///         - Zephyr UDC MAC: the device is also deconfigured, as the host forgets it.
    ///           Blocks until the c2usb thread has finished the pass that applied it, so the
    ///           callbacks it causes have run: the transfer callbacks still queued, the
    ///           functions' deinit (cancelling their transfers), and the power events.
    ///           Afterwards no function callback runs until open(), only the power event
    ///           delegate, on VBUS changes if the UDC driver detects them.
    ///           Don't call it while holding a lock that callbacks take.
    ///         - MCUX MAC: the device is also deconfigured, and suspended (unless unpowered).
    ///           Done in the USB ISR, which the call triggers, along with the callbacks it causes:
    ///           the functions' deinit (cancelling their transfers) and the power events.
    ///           It runs before returning, unless another thread is in an endpoint call meanwhile
    ///           (which masks the USB IRQ), then right after that call. Afterwards no function
    ///           callback runs until open(), only the power event delegate, on VBUS changes
    ///           if the driver detects them.
    void close() { mac_.stop(); }
    [[nodiscard]] bool is_open() const { return mac_.active(); }

    ~device() override { mac_.deinit(*this); }
    device(const device&) = delete;
    device& operator=(const device&) = delete;
    device(device&&) = delete;
    device& operator=(device&&) = delete;

  protected:
    virtual void get_descriptor(message& msg) const;
    void get_descriptor_dual_speed(message& msg) const;

    template <bool DUAL_SPEED>
    void get_descriptor_by_speed_support(message& msg) const
    {
        if constexpr (DUAL_SPEED)
        {
            return get_descriptor_dual_speed(msg);
        }
        else
        {
            return device::get_descriptor(msg);
        }
    }

    virtual bool set_speed_dependent_feature(message& msg) = 0;
    bool set_hs_feature(message& msg);

    device(usb::df::mac& mac, const product_info& prodinfo, usb::speeds speeds,
           uint8_t max_configs_count, vendor::extension& ext,
           const power_event_delegate& power_event_delegate)
        : mac_(mac),
          product_info_(prodinfo),
          extension_(ext),
          power_event_delegate_(power_event_delegate),
          speeds_(speeds),
          max_config_count_(max_configs_count)
    {
        mac_.init(*this, speeds);
    }

    void assign_function_istrings();
    void get_device_qualifier_descriptor(message& msg, usb::speed speed) const;
    void get_config_descriptor(message& msg, usb::speed speed) const;

    [[nodiscard]] uint8_t max_config_count() const { return max_config_count_; }

    [[nodiscard]] auto& get_extension() const { return extension_; }

  private:
    void get_function_string(istring index, string_message& smsg) const;
    void get_config_string(istring index, string_message& smsg) const;
    [[nodiscard]] istring get_config_istring(uint8_t config_index, usb::speed speed) const;
    [[nodiscard]] istring istr_config_base() const { return istr_config_base_; }

    void interface_control(message& msg,
                           void (function::*handler)(message&, const config::interface&));

    void get_string_descriptor(message& msg) const;
    void get_device_descriptor(message& msg) const;
    void get_bos_descriptor(message& msg) const;
    void set_address(message& msg) const;
    void set_configuration(config::view config, event ev = event::CONFIGURATION_CHANGE);
    void set_configuration(message& msg);
    void get_configuration(message& msg) const;
    void get_status(message& msg) const { return msg.send_value(mac_.std_status()); }

    void device_setup_request(message& msg);
    void endpoint_setup_request(message& msg);

    void delegate_power_event(event ev)
    {
        if (power_event_delegate_)
        {
            power_event_delegate_(*this, ev);
        }
    }

    // instead of a public API
    // MAC uses these calls below
    // while ep_callback directly delivered to the function
    friend class mac;

    void on_power_state_change(power::state new_state);
    void on_bus_reset(event ev);
    void on_detach();
    void on_control_request(message& msg);

    usb::df::mac& mac_;
    const product_info& product_info_;
    vendor::extension& extension_;
    // only set at construction, before the MAC is started, so the MAC context reads it safely
    const power_event_delegate power_event_delegate_;

    static constexpr istring ISTR_VENDOR_NAME = 0xFF;
    static constexpr istring ISTR_PRODUCT_NAME = 0xFE;
    static constexpr istring ISTR_SERIAL_NUMBER = 0xFD;
    static constexpr istring ISTR_GLOBAL_BASE = ISTR_SERIAL_NUMBER;

    const usb::speeds speeds_;
    const uint8_t max_config_count_;
    const uint8_t istr_config_base_{
        static_cast<uint8_t>(ISTR_GLOBAL_BASE - (max_config_count_ * speeds_.count())),
    };
};

/// @brief  The device_instance class is the high level controller of the USB link on the device
///         side. It manages the configurations and functions, and handles the device-related
///         control messages.
///
/// @tparam SPEEDS: Select which bus speeds may have an active configuration associated with it.
///         If only a single speed is supported, @ref set_configs API is available.
///
/// @tparam MAX_CONFIG_LIST_SIZE: The maximum allowed size of a config_list that is passed
///         through the set_configs and set_configs_for_speed methods.
///         When set to 1, local buffer is allocated so the @ref set_config_for_speed()
///         and @ref set_config() simplified APIs are available.
///         Most USB devices have a single configuration (per speed), therefore it defaults to 1.
///
template <usb::speeds SPEEDS, size_t MAX_CONFIG_LIST_SIZE = 1>
class device_instance : public device
{
    static_assert(not SPEEDS.includes(speed::NONE) and (SPEEDS.min <= SPEEDS.max));
    static_assert(MAX_CONFIG_LIST_SIZE > 0);
    static constexpr bool single_config() { return MAX_CONFIG_LIST_SIZE == 1; }

  public:
    device_instance(usb::df::mac& mac, const product_info& prodinfo,
                    vendor::extension& ext = vendor::extension::instance(),
                    const power_event_delegate& power_event_delegate = {})
        : device(mac, prodinfo, SPEEDS, MAX_CONFIG_LIST_SIZE, ext, power_event_delegate)
    {}
    device_instance(usb::df::mac& mac, const product_info& prodinfo,
                    const power_event_delegate& power_event_delegate)
        : device(mac, prodinfo, SPEEDS, MAX_CONFIG_LIST_SIZE, vendor::extension::instance(),
                 power_event_delegate)
    {}

    /// @brief  Sets the configuration list for a given bus speed.
    ///         The device shall be in detached (closed) state when calling this method.
    /// @param  configs: configuration list to use
    /// @param  speed: bus speed for which the configuration list is intended
    void set_configs_for_speed(const config::view_list& configs, usb::speed speed)
    {
        assert(SPEEDS.includes(speed));
        assert(not is_open());
        configs_store_[SPEEDS.offset(speed)] = configs;
        assign_function_istrings();
    }

    /// @brief  Simplification of @ref set_configs_for_speed() when only one speed is supported.
    /// @param  configs: configuration list to use
    void set_configs(const config::view_list& configs)
        requires(SPEEDS.count() == 1)
    {
        return set_configs_for_speed(configs, SPEEDS.min);
    }

    /// @brief  Simplification of @ref set_configs_for_speed() when single configuration storage is
    /// enabled.
    /// @param  config: single configuration to use
    /// @param  speed: bus speed for which the configuration is intended
    void set_config_for_speed(config::view config, usb::speed speed)
        // NOLINTNEXTLINE(readability-redundant-parentheses): required in a requires-clause
        requires(single_config())
    {
        assert(SPEEDS.includes(speed));
        config_list_store_[SPEEDS.offset(speed)][0] = config;
        return set_configs_for_speed(config_list_store_[SPEEDS.offset(speed)], speed);
    }

    /// @brief  Simplification of @ref set_configs_for_speed() when only one speed is supported and
    ///         single configuration storage is enabled.
    /// @param  config: single configuration to use
    void set_config(config::view config)
        requires(single_config() and (SPEEDS.count() == 1))
    {
        return set_config_for_speed(config, SPEEDS.min);
    }

    [[nodiscard]] config::view_list configs_by_speed(usb::speed speed) const override
    {
        auto configs = get_extension().configs_by_speed(*this, speed);
        if (not configs.empty())
        {
            return configs;
        }
        return configs_store_[SPEEDS.offset(speed)];
    }

  private:
    /// @brief Provides descriptors necessary for high-speed operation, on top of the standards
    /// ones.
    /// @param msg: the control message to reply to
    void get_descriptor(message& msg) const override
    {
        return get_descriptor_by_speed_support<SPEEDS.includes(
            usb::speeds(speed::FULL, speed::HIGH))>(msg);
    }

    bool set_speed_dependent_feature(message& msg) override
    {
        if constexpr (SPEEDS.includes(speed::HIGH))
        {
            return set_hs_feature(msg);
        }
        return false;
    }

    std::array<config::view_list, SPEEDS.count()> configs_store_{};
    using conditional_store_t =
        std::conditional_t<single_config(), std::array<std::array<config::view, 2>, SPEEDS.count()>,
                           std::monostate>;
    [[no_unique_address]] conditional_store_t config_list_store_{};
};
} // namespace usb::df
