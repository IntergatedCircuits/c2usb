// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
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
///
///         The flow of events:
///         1. The UDC driver reports its events in its own context (ISR or driver thread) to
///            post_event(), which only records them: the completed transfers and the resets
///            in the transfer FIFO, the bus levels in the event group.
///         2. The c2usb thread (worker()) wakes up on the event group, and processes the
///            events of each MAC: the bus levels, the SOF, then the FIFO in its order.
///         3. The FIFO entries are dispatched to the control endpoint's stage handling, or
///            to the data endpoints' transfer completion callbacks.
///         Endpoint calls (ep_send(), ep_receive(), ep_cancel(), ep_change_stall()) may come
///         from any thread, following the endpoint protocol of df::mac; everything else runs in
///         the c2usb thread (the USB dispatch context), except the lifecycle calls (init(),
///         deinit(), set_attached()) from the application. The protocol's atomic section is the UDC
///         driver's lock, which the c2usb thread needs to close or reopen an endpoint.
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

    /// @brief  Creates the MAC of a UDC driver instance.
    /// @param  dev: the UDC driver device
    /// @param  ctrl_ep_buf_size: the size of the control transfer buffer, allocated from the
    ///         UDC buffer pool. Only used when the UDC driver manages the control transfer
    ///         stages (Zephyr without udc_data::setup_valid). Otherwise it is IGNORED: c2usb
    ///         runs the stages with its own SETUP and status buffers, and the control buffer
    ///         takes what remains of CONFIG_UDC_BUF_POOL_SIZE after those and a reserve.
    /// @param  power_state: the initial power state, by default derived from the VBUS sensing
    ///         capabilities of the driver
    udc_mac(const ::device* dev, size_t ctrl_ep_buf_size);
    udc_mac(const ::device* dev, size_t ctrl_ep_buf_size, usb::power::state power_state);
    ~udc_mac();

    [[nodiscard]] const ::device* driver_device() const { return dev_; }

    /// @brief  The c2usb thread's entry point, serving all MACs.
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
    // the control buffer's memory; when c2usb runs the control stages, also the data stage's
    // buffer, along with the SETUP and status stage buffers (all three kept for the lifetime)
    ::net_buf* ctrl_buf_{};
    ::net_buf* setup_buf_{};
    ::net_buf* status_buf_{};

    // the FIFO of completed transfers (linked by net_buf::node) and the reset marker
    ::zephyr::spinlock fifo_lock_{};
    ::zephyr::slist ep_fifo_;
    ::zephyr::slist::node reset_marker_{};
    uint8_t pending_resets_{}; // the reset kinds at the marker, guarded by fifo_lock_
    uint8_t slot_{};           // the index of this MAC's bit group in the event group
#if CONFIG_UDC_ENABLE_SOF
    // only written in the ISR, as Cortex-M0+ has no atomic read-modify-write
    std::atomic<uint32_t> sof_ticks_;
#endif

    // construction and teardown
    void register_slot(usb::power::state power_state);
    void unregister_slot();

    // lifecycle, called by the application
    void init(const usb::speeds& speeds) override;
    void deinit() override;
    bool set_attached(bool attached) override;
    [[nodiscard]] atomic_state begin_atomic() const override;
    void end_atomic(atomic_state locked) const override;

    // UDC driver events, in the driver's context (ISR or driver thread)
    static int dispatch_event(const ::device* dev, const ::udc_event* event);
    int post_event(const ::udc_event& event);

    // the event group and the transfer FIFO, shared by the driver's and the c2usb thread
    void post_bus_levels(uint32_t levels, uint32_t mask, bool notify = true);
    void mark_reset(uint8_t kind);
    int push_ep_event(::net_buf* buf);
    ::net_buf* pop_ep_event(uint8_t& resets);
    size_t take_ep_events(endpoint::address addr, ::zephyr::slist& dest);
    bool is_ep_event_pending(::net_buf* buf);
    void discard_ep_events();
    void discard_ep_event(::net_buf* buf);

    // the c2usb thread's processing of the events
    void process_events(uint32_t events);
    /// @brief  Processes the transfers and resets of the FIFO, in their order.
    /// @return true if a reset was processed, after which the bus levels must be applied
    bool process_ordered_events();
    void process_ep_event(::net_buf* buf);

    // bus and power state
    void apply_bus_levels();
    /// @brief  Enables or disables the controller as active() and the power state require.
    ///         Only the c2usb thread changes the attachment, so the decision is never stale.
    void update_attachment();
    void enable();
    void disable();
    void keep_ctrl_bufs();
    void process_resets(uint8_t resets);

    // control endpoint: the stages of a control transfer
    // The `next` parameters are the buffers of the following stage that the UDC driver hands
    // over with the SETUP packet, when it manages the stages. They are nullptr when c2usb runs
    // the stages with its own buffers.
    void process_ctrl_ep_event(::net_buf* buf);
    void ctrl_setup_received(::net_buf* buf);
    ::net_buf* take_driver_stage_buf(::net_buf* setup);
    static ::net_buf* move_data_out(::net_buf* buf, usb::df::transfer t);
    void ctrl_start_data_out(::net_buf* next, const usb::df::transfer& rx);
    void ctrl_data_out_received(::net_buf* next, const usb::df::transfer& received);
    void ctrl_start_data_in(::net_buf* next, const usb::df::transfer& reply);
    void ctrl_start_status_in(::net_buf* next);
    void ctrl_stage_failed(::net_buf* buf);
    void ctrl_stall(::net_buf* next, usb::direction dir);
    void ctrl_abort_data_in();
    int ctrl_enqueue(::net_buf* buf);
    // only when c2usb runs the stages
    void ctrl_queue_setup();
    void ctrl_queue_status(usb::direction dir);
    ::net_buf* ctrl_prepare_data_buf(usb::direction dir, const usb::df::transfer& t);
    void control_complete(const message& msg, bool success) override;

    // data endpoints
    void allocate_endpoints(config::active_endpoint_view config = {},
                            bool notify_sof = false) override;
    [[nodiscard]] bool ep_enable(const usb::standard::descriptor::endpoint& desc) override;
    usb::result ep_disable(endpoint::address addr) override;
    usb::result ep_enqueue(const usb::df::transfer& xfer) override;
    usb::result ep_dequeue(endpoint::address addr) override;
    usb::result ep_halt(endpoint::address addr, bool stall) override;
    void complete_ep_transfer(::net_buf* buf, usb::df::transfer::outcome result);
    usb::result abort_ep_transfers(endpoint::address addr);
    [[nodiscard]] bool ep_is_stalled(usb::df::ep_handle eph) const override;
    usb::result ep_set_stall(endpoint::address addr);
    usb::result ep_clear_stall(endpoint::address addr);

    // device properties and requests
    [[nodiscard]] usb::speed speed() const override;
    [[nodiscard]] uint16_t control_ep_max_packet_size(usb::speed speed) const override;
    usb::result signal_remote_wakeup() override;
    bool setup_test_mode(uint8_t mode_selector) override;
};

} // namespace usb::df::zephyr
