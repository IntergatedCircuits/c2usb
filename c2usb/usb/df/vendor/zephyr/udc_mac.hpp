// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "usb/df/ep_flags.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/transfer.hpp"
#include <zephyr/cpu.hpp>
#include <zephyr/slist.hpp>

struct device;
struct net_buf;
struct udc_buf_info;
struct udc_event;

namespace usb::df::zephyr
{
/// @brief  The udc_mac implements the MAC interface to the Zephyr next USB device stack.
///         All MAC instances are serviced by a single c2usb thread.
class udc_mac : public df::mac
{
  public:
    static constexpr usb::speeds supported_speeds()
    {
        return {usb::speed::FULL
#if CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED
                ,
                usb::speed::HIGH
#endif
        };
    }

    udc_mac(const ::device* dev, size_t ctrl_ep_buf_size);
    udc_mac(const ::device* dev, size_t ctrl_ep_buf_size, usb::power::state power_state);
    ~udc_mac() override;

    [[nodiscard]] const ::device* driver_device() const { return dev_; }

    static void worker(void* p1, void* p2, void* p3);

  private:
    /// @brief  The bits of a MAC in the event group shared by all MACs.
    ///         The UDC driver events are split in two:
    ///         - The completed endpoint transfers are kept in order, in a FIFO of net_bufs.
    ///         - The bus state is kept in an event group: the latest VBUS and suspend levels,
    ///           which newer events overwrite, and the bus reset or power loss, which is kept
    ///           until it's processed. The reset's position in the FIFO is kept by a marker,
    ///           so the transfers before and after it are told apart.
    struct evt
    {
        // edges, consumed by the c2usb thread
        static constexpr uint32_t EP = 1U << 0;  // the transfer FIFO has entries
        static constexpr uint32_t BUS = 1U << 1; // the bus levels changed
        static constexpr uint32_t SOF = 1U << 2; // start of frame, any number of them
        static constexpr uint32_t EDGES = EP | BUS | SOF;
        // levels, overwritten by newer events
        static constexpr uint32_t VBUS = 1U << 4;
        static constexpr uint32_t SUSPENDED = 1U << 5;
        static constexpr uint32_t LEVELS = VBUS | SUSPENDED;
        // detached and deconfigured, set by the c2usb thread at the end of its pass,
        // for the thread waiting in stop()
        static constexpr uint32_t DETACHED = 1U << 6;

        // each MAC has a group of this many bits in the event group
        static constexpr unsigned SLOT_WIDTH = 8;
    };

    /// @brief  The kinds of reset that the marker in the transfer FIFO stands for.
    struct reset_kind
    {
        // bus reset: the device returns to its default state
        static constexpr uint8_t BUS = 1U << 0;
        // VBUS removed: the controller must be disabled as well
        static constexpr uint8_t POWER_LOSS = 1U << 1;
    };

    /// @brief  The position of a MAC's bit group in the event group.
    static constexpr unsigned slot_shift(size_t slot)
    {
        return static_cast<unsigned>(slot) * evt::SLOT_WIDTH;
    }
    [[nodiscard]] unsigned slot_shift() const { return slot_shift(slot_); }

    const ::device* dev_;
    usb::df::ep_flags stall_flags_;
    usb::df::ep_flags busy_flags_;
    std::span<::net_buf*> ep_bufs_;
    ::net_buf* ctrl_buf_{};
    ::net_buf* setup_buf_{};
    ::net_buf* status_buf_{};

    // the FIFO of completed transfers (linked by net_buf::node) and the reset marker
    ::zephyr::spinlock fifo_lock_{};
    ::zephyr::slist ep_fifo_;
    ::zephyr::slist::node reset_marker_{};
    uint8_t pending_resets_{}; // the reset kinds at the marker, guarded by fifo_lock_
    uint8_t slot_{};           // the index of this MAC's bit group in the event group

    static int dispatch_event(const ::device* dev, const ::udc_event* event);
    int post_event(const ::udc_event& event);
    void register_slot(usb::power::state power_state);
    void unregister_slot();
    void post_bus_levels(uint32_t levels, uint32_t mask, bool notify = true);
    void mark_reset(uint8_t kind);
    int push_ep_event(::net_buf* buf);
    ::net_buf* pop_ep_event(uint8_t& resets);
    size_t take_ep_events(endpoint::address addr, ::zephyr::slist& dest);
    bool is_ep_event_pending(::net_buf* buf);
    void discard_ep_events();
    static void discard_ep_event(::net_buf* buf);

    void process_events(uint32_t events);
    /// @brief  Processes the transfers and resets of the FIFO, in their order.
    /// @return true if a reset was processed, after which the bus levels must be applied
    bool process_ordered_events();
    void process_resets(uint8_t resets);
    void apply_bus_levels();

    int enqueue(::net_buf* buf);
    void ctrl_setup();
    void ctrl_status(usb::direction dir);
    void ctrl_stall(::net_buf* buf, usb::direction dir);
    bool set_attached(bool attached) override;
    /// @brief  Enables or disables the controller as active() and the power state require.
    ///         Only the c2usb thread changes the attachment, so the decision is never stale.
    void update_attachment();
    void enable();
    void disable();
    void allocate_endpoints(config::active_endpoint_view config = {},
                            bool notify_sof = false) override;
    [[nodiscard]] usb::df::ep_handle ep_address_to_handle(endpoint::address addr) const override;
    [[nodiscard]] endpoint::address ep_handle_to_address(usb::df::ep_handle eph) const;
    [[nodiscard]] usb::df::ep_handle ep_config_to_handle(const usb::df::config::endpoint& ep) const override;
    [[nodiscard]] ::net_buf* const& ep_handle_to_buf(usb::df::ep_handle eph) const;
    [[nodiscard]] usb::df::ep_handle ep_buf_to_handle(const ::net_buf* buf) const;

    void init(const usb::speeds& speeds) override;
    void deinit() override;
    usb::result signal_remote_wakeup() override;
    [[nodiscard]] usb::speed speed() const override;
    [[nodiscard]] uint16_t control_ep_max_packet_size(usb::speed speed) const override;

    bool is_in_control_buffer(const uint8_t* data, size_t size);
    static ::net_buf* move_data_out(::net_buf* buf, usb::df::transfer t);
    void process_ctrl_ep_event(::net_buf* buf, const ::udc_buf_info& info);
    void process_ctrl_ep(::net_buf* buf, const ::udc_buf_info& info);
    void process_ep_event(::net_buf* buf);
    void complete_ep_transfer(const ::net_buf* buf, usb::df::ep_handle eph,
                              usb::df::transfer::outcome result) const;

    usb::result abort_ep_transfers(endpoint::address addr);

    usb::result ep_set_stall(endpoint::address addr);
    usb::result ep_clear_stall(endpoint::address addr);
    usb::result ep_transfer(const usb::df::transfer& xfer, usb::direction dir);

    usb::df::ep_handle ep_open(const usb::df::config::endpoint& ep) override;
    usb::result ep_send(const usb::df::transfer& xfer) override;
    usb::result ep_receive(const usb::df::transfer& xfer) override;
    usb::result ep_close(usb::df::ep_handle& eph) override;
    usb::result ep_cancel(usb::df::ep_handle eph) override;
    [[nodiscard]] bool ep_is_stalled(usb::df::ep_handle eph) const override;
    usb::result ep_change_stall(usb::df::ep_handle eph, bool stall) override;

    bool setup_test_mode(uint8_t mode_selector) override;
};

} // namespace usb::df::zephyr
