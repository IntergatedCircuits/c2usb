// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <vector>
#include "c2usb.hpp"
#include "fake_mac.hpp"
#include "usb/class/cdc.hpp"
#include "usb/class/cdc_ncm_ntb.hpp"
#include "usb/df/class/cdc_ncm.hpp"
#include "usb/df/config_factory.hpp"
#include "usb/df/device.hpp"
#include "usb/product_info.hpp"
#include "usb/standard/requests.hpp"
#include <string_view>

namespace test
{
/// @brief  The @ref fake_mac with a device on it, that takes the host's requests, which run in the
///         calling thread: the device context.
class device_mac : public fake_mac
{
  public:
    device_mac() { set_control_buffer(control_buffer_); }

    /// @brief  Performs a control transfer.
    /// @param  data: the data of a control write
    /// @return the data of a control read, otherwise empty; nullopt if the request was stalled
    std::optional<std::vector<uint8_t>> control(const usb::control::request& req,
                                                const std::vector<uint8_t>& data = {})
    {
        request() = req;
        auto xfer = control_ep_setup();
        if (xfer.stalled())
        {
            return std::nullopt;
        }
        std::vector<uint8_t> reply;
        if ((req.direction() == usb::direction::OUT) and (req.wLength > 0))
        {
            assert(data.size() <= xfer.size());
            std::ranges::copy(data, xfer.data());
            if (not control_ep_data(usb::direction::OUT,
                                    transfer(xfer.data(), static_cast<uint16_t>(data.size()))))
            {
                return std::nullopt;
            }
        }
        else
        {
            const auto size = std::min<size_t>(xfer.size(), req.wLength);
            reply.assign(xfer.data(), xfer.data() + size);
        }
        control_ep_status();
        return reply;
    }
    void set_power(usb::power::state new_state) { set_power_state(new_state); }

  private:
    alignas(std::uintptr_t) std::array<uint8_t, 256> control_buffer_{};
};

using datagram = std::vector<uint8_t>;

/// @brief  Reads the datagrams of an NTB16, as a host does.
/// @return nullopt if the NTB is invalid
inline std::optional<std::vector<datagram>> decode_ntb(const std::span<const uint8_t>& ntb)
{
    using namespace usb::cdc::ncm;
    if (not is_valid_ntb<16>(ntb))
    {
        return std::nullopt;
    }
    std::vector<datagram> datagrams;
    const auto* hdr = c2usb::std_layout_cast<const ntb::header<16>*>(ntb.data());
    for (size_t index = hdr->NdpIndex; index != 0;)
    {
        const auto* dpt =
            c2usb::std_layout_cast<const ntb::datagram_pointer_table<16>*>(ntb.data() + index);
        for (const auto* dg = dpt->Datagram; dg->DatagramIndex != 0; ++dg)
        {
            const auto* begin = ntb.data() + dg->DatagramIndex;
            datagrams.emplace_back(begin, begin + dg->DatagramLength);
        }
        index = dpt->NextNdpIndex;
    }
    return datagrams;
}

/// @brief  An NCM function in a full speed device, on a port that the test drives as the host.
///         It only uses the API of the function that is stable across its implementations.
/// @tparam TNetif: the network interface, a default constructible
///         `usb::df::cdc::ncm::network_interface`
/// @tparam NTB_BYTES: the size of an NTB buffer
/// @tparam NTB_COUNT: the number of NTB buffers per direction
template <class TNetif, size_t NTB_BYTES = 256, size_t NTB_COUNT = 2>
struct ncm_fixture
{
    using address = usb::endpoint::address;
    using ncm_state = usb::df::cdc::ncm::state;
    using outcome = usb::df::transfer::outcome;

    static constexpr address OUT_EP{0x02};
    static constexpr address IN_EP{0x82};
    static constexpr address NOTIFY_EP{0x81};
    static constexpr uint16_t MPS = 64;
    static constexpr usb::cdc::mac_address HOST_ADDRESS{2, 0, 0, 0, 0, 1};
    static constexpr usb::product_info PRODUCT{0x1234, "c2usb", 0x5678, "NCM test",
                                               usb::version("1.0")};

    usb::df::cdc::ncm::ntb_buffer<NTB_BYTES, NTB_BYTES, NTB_COUNT> buffers{};
    device_mac mac;
    TNetif netif;
    usb::df::cdc::ncm::function func{HOST_ADDRESS, netif, buffers};
    usb::df::config::elements<7> cfg{usb::df::config::make_config(
        usb::df::config::header(usb::df::config::power::bus(100)),
        func.config_entry(usb::speed::FULL, OUT_EP, IN_EP, NOTIFY_EP, 1))};
    usb::df::device_instance<usb::speeds(usb::speed::FULL)> device{mac, PRODUCT};

    ncm_fixture() { device.set_config(cfg); }
    ~ncm_fixture() { set_configuration(0); }
    ncm_fixture(const ncm_fixture&) = delete;
    ncm_fixture& operator=(const ncm_fixture&) = delete;
    ncm_fixture(ncm_fixture&&) = delete;
    ncm_fixture& operator=(ncm_fixture&&) = delete;

    bool set_configuration(uint8_t value)
    {
        return mac.control({usb::standard::device::SET_CONFIGURATION, value}).has_value();
    }
    bool set_alt_setting(uint8_t value)
    {
        return mac.control({usb::standard::interface::SET_INTERFACE, value, 1}).has_value();
    }
    /// @brief  Completes the notification that connect() or disconnect() queued.
    bool complete_notification(outcome result = outcome::SUCCESS)
    {
        return mac.complete(NOTIFY_EP, std::nullopt, result);
    }
    bool connect()
    {
        return (func.connect() == c2usb::result::ok) and complete_notification() and
               (func.get_state() == ncm_state::CONNECTED);
    }
    bool disconnect()
    {
        return (func.disconnect() == c2usb::result::ok) and complete_notification() and
               (func.get_state() == ncm_state::ENABLED);
    }
    /// @brief  The host configures the device, enables the data interface, and the link connects.
    bool bring_up() { return set_configuration(1) and set_alt_setting(1) and connect(); }
};

} // namespace test
