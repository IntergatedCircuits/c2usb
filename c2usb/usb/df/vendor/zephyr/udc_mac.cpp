// SPDX-License-Identifier: MPL-2.0
#include "usb/df/vendor/zephyr/udc_mac.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cerrno>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <tuple>
#include <utility>
#include "c2usb.hpp"
#include "compatibility_helper.hpp"
#include "usb/base.hpp"
#include "usb/control.hpp"
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
#include "usb/df/message.hpp"
#include "usb/df/transfer.hpp"
#include "usb/endpoint.hpp"
#include "usb/speeds.hpp"
#include <zephyr/event_group.hpp>
#include <zephyr/logging/log.h>
extern "C"
{
#include "drivers/usb/udc_vbus.h"
#include <zephyr/drivers/usb/udc.h>
}

// Zephyr logging macro
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables,misc-use-internal-linkage)
LOG_MODULE_REGISTER(c2usb, CONFIG_C2USB_UDC_MAC_LOG_LEVEL);

// Zephyr's net_buf and udc_event APIs use unions
// NOLINTBEGIN(cppcoreguidelines-pro-type-union-access)

// keeping compatibility with multiple Zephyr versions
#define UDC_CAPS_FLAG(tret, name, defvalue)                                                        \
    template <typename T>                                                                          \
    concept Concept_##name = requires(T t) {                                                       \
        { t.name } -> std::convertible_to<tret>;                                                   \
    };                                                                                             \
    template <Concept_##name T>                                                                    \
    static constexpr auto name(const T& obj)                                                       \
    {                                                                                              \
        return static_cast<tret>(obj.name);                                                        \
    }                                                                                              \
    template <typename T>                                                                          \
    static constexpr auto name(const T&)                                                           \
    {                                                                                              \
        return defvalue;                                                                           \
    }
UDC_CAPS_FLAG(bool, addr_before_status, false)
UDC_CAPS_FLAG(bool, can_detect_vbus, false)
UDC_CAPS_FLAG(bool, out_ack, false)
UDC_CAPS_FLAG(int, mps0, 3)

namespace usb::df::zephyr
{
// https://github.com/zephyrproject-rtos/zephyr/pull/103493
// Without udc_data::setup_valid the UDC driver manages the control transfer stages: it reports
// the SETUP packet with the buffers of the next stages chained to it (a control write's data is
// received already), and c2usb gives those back. Otherwise c2usb runs the stages itself, with
// its own SETUP, data and status stage buffers.
template <typename T>
concept UdcDataHasSetupValid = requires(T t) { t.setup_valid; };
constexpr bool UDC_MANAGED_CTRL = !UdcDataHasSetupValid<::udc_data>;
// weak declarations, so it also links with Zephyr versions that don't provide these functions
// NOLINTBEGIN(readability-redundant-declaration)
extern "C"
{
    int udc_purge_queues(const ::device* dev) __attribute__((weak));
    bool udc_ep_queue_is_empty(const ::device* dev, uint8_t ep) __attribute__((weak));
}
// NOLINTEND(readability-redundant-declaration)

//------------------------------------------------------------------------------------------------
// The c2usb thread, the event group and the MAC slots
//------------------------------------------------------------------------------------------------

// All MACs share the c2usb thread, and its event group, in which each MAC has a slot:
// a group of bits, see udc_mac::evt.
constexpr size_t MAX_SLOTS = 2; // increase if more UDC instances are used at once

// Zephyr macro
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables,misc-use-internal-linkage)
K_EVENT_DEFINE(udc_mac_events);
static auto& events()
{
    return *reinterpret_cast<::zephyr::event_group*>(&udc_mac_events);
}

static std::array<std::atomic<udc_mac*>, MAX_SLOTS> mac_slots;

constexpr bool UDC_INIT_HAS_CTX = c2usb::function_arg_count(udc_init) == 3;
template <typename T>
static udc_mac* get_event_ctx(T* dev)
    requires UDC_INIT_HAS_CTX
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): the UDC API stores it as const void*
    return const_cast<udc_mac*>(static_cast<const udc_mac*>(udc_get_event_ctx(dev)));
}
template <typename T>
static udc_mac* get_event_ctx(T* dev)
    requires(!UDC_INIT_HAS_CTX)
{
    for (auto& mac : mac_slots)
    {
        udc_mac* mac_raw = mac.load();
        if (mac_raw and (mac_raw->driver_device() == dev))
        {
            return mac_raw;
        }
    }
    return nullptr;
}

static k_thread udc_mac_thread;

static bool in_usb_thread()
{
    return k_current_get() == &udc_mac_thread;
}

static int udc_mac_preinit()
{
    static K_THREAD_STACK_DEFINE(stack, CONFIG_C2USB_UDC_MAC_THREAD_STACK_SIZE);

    k_thread_create(&udc_mac_thread, stack, K_THREAD_STACK_SIZEOF(stack), &udc_mac::worker, nullptr,
                    nullptr, nullptr, K_PRIO_COOP(8), 0, K_NO_WAIT);
    k_thread_name_set(&udc_mac_thread, "c2usb");
    return 0;
}

SYS_INIT(udc_mac_preinit, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE);

static ::net_buf* to_buf(::zephyr::slist::node* node)
{
    return CONTAINER_OF(node, ::net_buf, node);
}

//------------------------------------------------------------------------------------------------
// Construction and teardown
//------------------------------------------------------------------------------------------------

/// @brief Whether the power state follows the Vbus events of the UDC driver.
static bool follows_vbus(const ::device* dev)
{
    return udc_vbus_available(dev) or
           (IS_ENABLED(CONFIG_C2USB_UDC_MAC_INITIAL_POWER_OFF) and can_detect_vbus(udc_caps(dev)));
}

static power::state initial_power_state(const ::device* dev)
{
    if (udc_vbus_available(dev))
    {
        // the VBUS sense GPIO can be read before the UDC is initialized
        return udc_vbus_present(dev) ? power::state::L2_SUSPEND : power::state::L3_OFF;
    }
    return follows_vbus(dev) ? power::state::L3_OFF : power::state::L2_SUSPEND;
}

/// @brief  Allocates one of the control stage buffers that c2usb keeps for its lifetime,
///         when it runs the control stages.
static ::net_buf* alloc_ctrl_stage_buf(const ::device* dev, endpoint::address addr, size_t size,
                                       control::stage stage)
{
    auto* buf = udc_ep_buf_alloc(dev, addr, size);
    assert(buf != nullptr);
    auto& info = *udc_get_buf_info(buf);
    info.setup = (stage == control::stage::SETUP);
    info.data = (stage == control::stage::DATA);
    info.status = (stage == control::stage::STATUS);
    return buf;
}

udc_mac::udc_mac(const ::device* dev, size_t ctrl_ep_buf_size)
    : udc_mac(dev, ctrl_ep_buf_size, initial_power_state(dev))
{}

udc_mac::udc_mac(const ::device* dev, size_t ctrl_ep_buf_size, usb::power::state power_state)
    : mac(power_state), dev_(dev)
{
    if constexpr (UDC_MANAGED_CTRL)
    {
        // the control buffer's memory, sized as requested
        ctrl_buf_ = udc_ep_buf_alloc(dev_, endpoint::address::control_in(), ctrl_ep_buf_size);
        assert(ctrl_buf_ != nullptr);
    }
    else
    {
        const size_t ctrl_ep_min_rx = udc_mac::control_ep_max_packet_size(speed::HIGH);
        setup_buf_ = alloc_ctrl_stage_buf(dev_, endpoint::address::control_out(), ctrl_ep_min_rx,
                                          control::stage::SETUP);
        status_buf_ = alloc_ctrl_stage_buf(dev_, endpoint::address::control_out(), ctrl_ep_min_rx,
                                           control::stage::STATUS);

        // NOTE: ctrl_ep_buf_size is ignored here: the control buffer, which is also the data
        // stage's buffer, takes what remains of the UDC buffer pool.
        constexpr size_t granularity = std::max<size_t>(8, USB_BUF_GRANULARITY);
        constexpr size_t pool_size = CONFIG_UDC_BUF_POOL_SIZE;
        // worst case: the heap's metadata with one buffer's chunk, the other two buffers' chunks,
        // and alignment padding (data transfers' zero-sized buffers don't take heap memory)
        constexpr size_t heap_overhead = (Z_HEAP_MIN_SIZE_FOR(pool_size) - pool_size) +
                                         (2 * _Z_HEAP_AC(0)) + (3 * USB_BUF_ALIGN);
        const size_t stage_bufs =
            USB_BUF_ROUND_UP(setup_buf_->size) + USB_BUF_ROUND_UP(status_buf_->size);
        assert(pool_size > (heap_overhead + stage_bufs + granularity));
        const size_t pool_free = pool_size - heap_overhead - stage_bufs;
        ctrl_buf_ =
            alloc_ctrl_stage_buf(dev_, endpoint::address::control_in(),
                                 pool_free / granularity * granularity, control::stage::DATA);
    }
    set_control_buffer(std::span<uint8_t>(ctrl_buf_->data, ctrl_buf_->size));

    register_slot(power_state);
}

udc_mac::~udc_mac()
{
    // the kept buffers might have extra references (see deinit()), and the data stage
    // pointed ctrl_buf_ elsewhere
    if constexpr (not UDC_MANAGED_CTRL)
    {
        setup_buf_->ref = 1;
        status_buf_->ref = 1;
        udc_ep_buf_free(dev_, setup_buf_);
        udc_ep_buf_free(dev_, status_buf_);
    }
    ctrl_buf_->ref = 1;
    ctrl_buf_->__buf = control_buffer().data();
    udc_ep_buf_free(dev_, ctrl_buf_);
    unregister_slot();
}

inline void udc_mac::register_slot(usb::power::state power_state)
{
    for (size_t slot = 0; slot < mac_slots.size(); ++slot)
    {
        udc_mac* expected = nullptr;
        if (mac_slots[slot].compare_exchange_strong(expected, this))
        {
            slot_ = static_cast<uint8_t>(slot);
            // the bus is suspended until it's reset or resumed, and without VBUS detection
            // VBUS is assumed to be present
            uint32_t levels = evt::SUSPENDED;
            if (power_state != power::state::L3_OFF)
            {
                levels |= evt::VBUS;
            }
            post_bus_levels(levels, evt::LEVELS | evt::DETACHED | evt::EDGES, false);
            return;
        }
    }
    assert(false); // increase MAX_SLOTS if this really ever occurs
}

inline void udc_mac::unregister_slot()
{
    events().clear((evt::LEVELS | evt::DETACHED | evt::EDGES) << slot_shift());
    udc_mac* expected = this;
    [[maybe_unused]] bool removed = mac_slots[slot_].compare_exchange_strong(expected, nullptr);
    assert(removed);
}

//------------------------------------------------------------------------------------------------
// Lifecycle, called by the application
//------------------------------------------------------------------------------------------------

void udc_mac::init(const usb::speeds& speeds)
{
    assert(control_ep_max_packet_size(speeds.max) <= control_buffer_capacity());
    [[maybe_unused]] auto ret = invoke_function(udc_init, dev_, &udc_mac::dispatch_event, this);
    assert(ret == 0 and "Failed to initialize UDC");

    if (udc_vbus_available(dev_))
    {
        // reports the current state too, as the UDC driver cannot
        ret = udc_vbus_enable(dev_);
        assert(ret == 0 and "Failed to enable VBUS sensing");
    }
}

void udc_mac::deinit()
{
    udc_vbus_disable(dev_);
    [[maybe_unused]] auto ret = udc_shutdown(dev_);
    assert(ret == 0 and "Failed to shutdown UDC");

    // the driver doesn't report anymore, the reported transfers are obsolete
    discard_ep_events();

    if constexpr (not UDC_MANAGED_CTRL)
    {
        // the purge unreferences the queued buffers, the extra reference keeps the ones
        // of c2usb allocated
        ctrl_buf_->ref = 2;
        setup_buf_->ref = 2;
        status_buf_->ref = 2;
        ret = udc_purge_queues(dev_);
        assert(ret == 0 and "Failed to purge endpoint queues");
    }

    if (follows_vbus(dev_))
    {
        // Vbus changes are not reported while the driver is shut down,
        // the next udc_init() reports Vbus if it is present by then
        // NOLINTNEXTLINE(readability-suspicious-call-argument): the level and its mask
        post_bus_levels(evt::SUSPENDED, evt::LEVELS, false);
        set_power_state(power::state::L3_OFF);
    }
}

bool udc_mac::set_attached(bool attached)
{
    // The c2usb thread can't wait for itself, and can't deinitialize the function whose callback
    // calls this. See device::close().
    assert(not in_usb_thread() and not k_is_in_isr());
    // The c2usb thread applies active(), which the caller has already published.
    if (attached)
    {
        // completes asynchronously, as it waits for VBUS anyway
        post_bus_levels(0, 0);
        return true;
    }
    // Detaching must complete before returning, as deinit() can only shut down a disabled
    // controller, and no function callback may follow.
    events().clear(evt::DETACHED << slot_shift());
    post_bus_levels(0, 0);
    std::ignore = events().shared_wait_any(evt::DETACHED << slot_shift());
    return false;
}

//------------------------------------------------------------------------------------------------
// UDC driver events, in the driver's context (ISR or driver thread): only recorded here
//------------------------------------------------------------------------------------------------

int udc_mac::dispatch_event(const ::device* dev, const ::udc_event* event)
{
    auto* mac = get_event_ctx(dev);
    if (mac == nullptr) [[unlikely]]
    {
        return -ENODEV;
    }
    return mac->post_event(*event);
}

int udc_mac::post_event(const ::udc_event& event)
{
    switch (event.type)
    {
    case UDC_EVT_EP_REQUEST:
        // aborted transfers are also reported
        return push_ep_event(event.buf);
    case UDC_EVT_VBUS_READY:
        post_bus_levels(evt::VBUS, evt::VBUS);
        return 0;
    case UDC_EVT_VBUS_REMOVED:
        // The power loss is processed at its place in the transfer FIFO, the level is only
        // recorded here. A detached device is also suspended.
        // NOLINTNEXTLINE(readability-suspicious-call-argument): the level and its mask
        post_bus_levels(evt::SUSPENDED, evt::LEVELS, false);
        mark_reset(reset_kind::POWER_LOSS);
        return 0;
    case UDC_EVT_RESET:
        // the reset ends suspend, it's processed at its place in the transfer FIFO
        post_bus_levels(0, evt::SUSPENDED, false);
        mark_reset(reset_kind::BUS);
        return 0;
    case UDC_EVT_SUSPEND:
        post_bus_levels(evt::SUSPENDED, evt::SUSPENDED);
        return 0;
    case UDC_EVT_RESUME:
        post_bus_levels(0, evt::SUSPENDED);
        return 0;
    case UDC_EVT_SOF:
        std::ignore = events().set(evt::SOF << slot_shift());
        return 0;
    case UDC_EVT_ERROR:
    default:
        // there's nothing to do about them
        return 0;
    }
}

//------------------------------------------------------------------------------------------------
// The event group and the transfer FIFO, shared by the driver's context and the c2usb thread
//------------------------------------------------------------------------------------------------

void udc_mac::post_bus_levels(uint32_t levels, uint32_t mask, bool notify)
{
    const uint32_t edge = notify ? evt::BUS : 0;
    std::ignore = events().modify((levels | edge) << slot_shift(), (mask | edge) << slot_shift());
}

void udc_mac::mark_reset(uint8_t kind)
{
    {
        // Any number of resets since the last processing is one for the device: everything
        // queued before the last one belongs to the previous bus session.
        const ::zephyr::critical_section cs{fifo_lock_};
        ep_fifo_.remove(reset_marker_);
        ep_fifo_.push_back(reset_marker_);
        pending_resets_ |= kind;
    }
    std::ignore = events().set(evt::EP << slot_shift());
}

inline int udc_mac::push_ep_event(::net_buf* buf)
{
    bool linked = false;
    {
        const ::zephyr::critical_section cs{fifo_lock_};
        // The FIFO links the buffers through net_buf::node, linking one twice would corrupt it.
        linked = ep_fifo_.contains(buf->node);
        if (not linked) [[likely]]
        {
            ep_fifo_.push_back(buf->node);
        }
    }
#ifndef NDEBUG
    if (linked) [[unlikely]]
    {
        LOG_ERR("EP %x buf %p completed again before processing", udc_get_buf_info(buf)->ep,
                (void*)buf);
        assert(false);
        return -EALREADY;
    }
#endif
    std::ignore = events().set(evt::EP << slot_shift());
    return 0;
}

/// @return the next transfer, or nullptr: at the reset marker with @p resets set to its kinds,
///         or when the FIFO is empty
::net_buf* udc_mac::pop_ep_event(uint8_t& resets)
{
    const ::zephyr::critical_section cs{fifo_lock_};
    auto* node = ep_fifo_.pop_front();
    if (node == &reset_marker_)
    {
        resets = std::exchange(pending_resets_, 0);
        return nullptr;
    }
    return (node != nullptr) ? to_buf(node) : nullptr;
}

inline size_t udc_mac::take_ep_events(endpoint::address addr, ::zephyr::slist& dest)
{
    const ::zephyr::critical_section cs{fifo_lock_};
    return ep_fifo_.splice_if(
        dest, [this, addr](::zephyr::slist::node& node)
        { return (&node != &reset_marker_) and (udc_get_buf_info(to_buf(&node))->ep == addr); });
}

inline bool udc_mac::is_ep_event_pending(::net_buf* buf)
{
    const ::zephyr::critical_section cs{fifo_lock_};
    return ep_fifo_.contains(buf->node);
}

void udc_mac::discard_ep_events()
{
    while (true)
    {
        uint8_t resets = 0;
        if (auto* buf = pop_ep_event(resets); buf != nullptr)
        {
            discard_ep_event(buf);
        }
        else if (resets == 0)
        {
            // the FIFO is empty (a reset marker is dropped)
            return;
        }
    }
}

/// @brief  Gives back a completed control buffer: the managed driver's are freed,
///         the ones of c2usb are kept.
static void ctrl_release([[maybe_unused]] ::net_buf* buf)
{
    if constexpr (UDC_MANAGED_CTRL)
    {
        net_buf_unref(buf);
    }
}

void udc_mac::discard_ep_event(::net_buf* buf)
{
    endpoint::address addr{udc_get_buf_info(buf)->ep};
    if (addr.number() == 0)
    {
        return ctrl_release(buf);
    }
    // each transfer has its own buffer, and the endpoint's claim ends with it
    net_buf_unref(buf);
    busy_flags_.clear(addr);
}

//------------------------------------------------------------------------------------------------
// The c2usb thread: processing the events
//------------------------------------------------------------------------------------------------

void udc_mac::worker([[maybe_unused]] void* p1, [[maybe_unused]] void* p2,
                     [[maybe_unused]] void* p3)
{
    static_assert(slot_shift(MAX_SLOTS) <= 32, "the event group is too small for MAX_SLOTS");
    constexpr uint32_t all_edges = []
    {
        uint32_t mask = 0;
        for (size_t slot = 0; slot < MAX_SLOTS; ++slot)
        {
            mask |= evt::EDGES << slot_shift(slot);
        }
        return mask;
    }();

    while (true)
    {
        const auto all_events = events().wait_any(all_edges);
        for (size_t slot = 0; slot < mac_slots.size(); ++slot)
        {
            const uint32_t slot_events = (all_events >> slot_shift(slot)) & evt::EDGES;
            if (slot_events == 0)
            {
                continue;
            }
            if (auto* mac = mac_slots[slot].load(); mac != nullptr)
            {
                mac->process_events(slot_events);
            }
        }
    }
}

void udc_mac::process_events(uint32_t events)
{
    if (not initialized()) [[unlikely]]
    {
        discard_ep_events();
        return;
    }
    if ((events & evt::BUS) != 0)
    {
        apply_bus_levels();
    }
    // The SOF has no order with the levels, it might predate a suspend that is applied already.
    if (((events & evt::SOF) != 0) and (power_state() == power::state::L0_ON) and
        udc_is_enabled(dev_))
    {
        sof_trigger();
    }
    // the FIFO is checked anyway, as the last pass might have left entries
    if (process_ordered_events())
    {
        // The levels were applied before the reset was reached in the FIFO, and might be newer:
        // after a power loss VBUS might be back already (to attach again), and the bus reset
        // sets L0 while the bus might be suspended since.
        apply_bus_levels();
    }
    if (not active() and not udc_is_enabled(dev_))
    {
        // Reported at the end of the pass, so the callbacks the detach caused have all run.
        // A disabled controller is also deconfigured: apply_bus_levels() deconfigures after
        // disabling, and the power loss deconfigures with L3_OFF.
        // Only stop() clears active(), and open() can't be called while it waits, so this
        // can't be a pass that predates the stop() and leaves the device attached.
        post_bus_levels(evt::DETACHED, evt::DETACHED, false);
    }
}

bool udc_mac::process_ordered_events()
{
    bool reset = false;
    while (true)
    {
        uint8_t resets = 0;
        auto* buf = pop_ep_event(resets);
        if (resets != 0)
        {
            process_resets(resets);
            reset = true;
            continue;
        }
        if (buf == nullptr)
        {
            return reset;
        }
        if (power_state() == power::state::L3_OFF) [[unlikely]]
        {
            LOG_DBG("EP %x event while bus off", udc_get_buf_info(buf)->ep);
            discard_ep_event(buf);
            continue;
        }
        if ((endpoint::address(udc_get_buf_info(buf)->ep).number() == 0) and
            not udc_is_enabled(dev_)) [[unlikely]]
        {
            // the host is gone with the detach, so is the control transfer
            LOG_DBG("EP %x event while detached", udc_get_buf_info(buf)->ep);
            discard_ep_event(buf);
            continue;
        }
        process_ep_event(buf);
    }
}

void udc_mac::process_ep_event(::net_buf* buf)
{
    const auto& info = *udc_get_buf_info(buf);
    endpoint::address addr{info.ep};
    if (addr.number() == 0)
    {
        return process_ctrl_ep_event(buf);
    }
    if (not open_flags_.test(addr)) [[unlikely]]
    {
        // closing the endpoint delivered the cancellations of the reported transfers
        LOG_WRN("EP %x completion reported after closing", info.ep);
        discard_ep_event(buf);
        return;
    }

    if (info.err == -ECONNABORTED)
    {
        // dequeued by a stall, or by a cancellation from another thread
        LOG_DBG("EP %x transfer aborted", info.ep);
    }
    else if (info.err != 0)
    {
        LOG_ERR("EP %x error:%d", info.ep, info.err);
    }
    complete_ep_transfer(buf, info.err == 0 ? transfer::outcome::SUCCESS
                                            : transfer::outcome::CANCELLED);
}

//------------------------------------------------------------------------------------------------
// Bus and power state, in the c2usb thread
//------------------------------------------------------------------------------------------------

void udc_mac::apply_bus_levels()
{
    const uint32_t levels = events().get() >> slot_shift();
    // powering off is done by the power loss, in order with the transfers
    if ((power_state() == power::state::L3_OFF) and ((levels & evt::VBUS) != 0))
    {
        set_power_state(power::state::L2_SUSPEND);
    }
    update_attachment();
    if (not udc_is_enabled(dev_))
    {
        // the device is deconfigured before it's suspended, in case it was detached by stop()
        detached();
    }
    if (power_state() == power::state::L3_OFF)
    {
        return;
    }
    // a detached device is suspended
    const bool suspended = ((levels & evt::SUSPENDED) != 0) or not udc_is_enabled(dev_);
    set_power_state(suspended ? power::state::L2_SUSPEND : power::state::L0_ON);
}

void udc_mac::update_attachment()
{
    assert(in_usb_thread());
    // without VBUS the device stays detached, it's attached when VBUS is reported
    const bool attach = active() and (power_state() != power::state::L3_OFF);
    if (attach == udc_is_enabled(dev_))
    {
        return;
    }
    if (attach)
    {
        enable();
        return;
    }
    disable();
    // Without the pull-up the host sees a disconnect, and the controller is off, so no
    // bus event reports it. A detached device is suspended, the caller applies it.
    post_bus_levels(evt::SUSPENDED, evt::SUSPENDED, false);
}

void udc_mac::enable()
{
    // c2usb provides the SETUP buffer, unless it's still queued from before
    bool queue_setup = false;
    if constexpr (not UDC_MANAGED_CTRL)
    {
        queue_setup = udc_ep_queue_is_empty(dev_, USB_CONTROL_EP_OUT);
    }
    [[maybe_unused]] auto ret = udc_enable(dev_);
    assert(ret == 0 and "Failed to enable UDC");
    if (queue_setup)
    {
        ctrl_queue_setup();
    }
}

void udc_mac::disable()
{
    [[maybe_unused]] auto ret = udc_disable(dev_);
    assert(ret == 0 and "Failed to disable UDC");
}

inline void udc_mac::process_resets(uint8_t resets)
{
    if ((resets & reset_kind::POWER_LOSS) != 0)
    {
        // supersedes the bus reset, the device returns to its default state when powered off
        if (udc_is_enabled(dev_))
        {
            // not update_attachment(), as there is no suspend before power off;
            // it runs in apply_bus_levels() after the FIFO, and reports the detach
            disable();
        }
        set_power_state(power::state::L3_OFF);
    }
    else if ((power_state() != power::state::L3_OFF) and udc_is_enabled(dev_))
    {
        bus_reset();
        [[maybe_unused]] auto ret = udc_set_address(dev_, 0);
        assert(ret == 0);
        // control endpoints are opened in udc_init
        // clear leftover pending ctrl data
        ctrl_abort_data_in();
    }
}

//------------------------------------------------------------------------------------------------
// Control endpoint, in the c2usb thread
//
// The stages of a control transfer, and who drives them in the two modes:
//   SETUP received -> ctrl_setup_received(), then depending on the request:
//   - control write: ctrl_start_data_out(): the driver received the data with the SETUP packet
//                    (managed), or c2usb receives it into the control buffer;
//                    then ctrl_data_out_received() -> ctrl_start_status_in() or ctrl_stall()
//   - control read:  ctrl_start_data_in(), the status OUT stage is queued with it (not managed);
//                    the data IN completion ends the transfer if the controller acknowledges
//                    the status OUT stage by itself, otherwise the status completion does
//   - no data:       ctrl_start_status_in()
//   A failed stage: ctrl_stage_failed(). A rejected request: ctrl_stall().
//------------------------------------------------------------------------------------------------

inline void udc_mac::process_ctrl_ep_event(::net_buf* buf)
{
    const auto& info = *udc_get_buf_info(buf);
    const direction dir = endpoint::address(info.ep).direction();

    // the managed driver's SETUP packets are processed as they come, whatever err says
    if (info.setup and (UDC_MANAGED_CTRL or (info.err == 0)))
    {
        return ctrl_setup_received(buf);
    }
    if (info.err == 0)
    {
        if (info.data and (dir == direction::OUT) and not UDC_MANAGED_CTRL)
        {
            // the base class bounds the received length by wLength
            const auto len = static_cast<usb::df::transfer::size_type>(
                std::min<size_t>(buf->len, std::numeric_limits<uint16_t>::max()));
            return ctrl_data_out_received(nullptr, {buf->data, len});
        }
        if (info.data and (dir == direction::IN))
        {
            ctrl_release(buf);
            // without the status OUT stage, which the controller acknowledges by itself,
            // the transfer ends with the data IN stage
            if (control_ep_data(dir, {}) and out_ack(udc_caps(dev_)))
            {
                control_ep_status();
            }
            return;
        }
        if (info.status)
        {
            ctrl_release(buf);
            return control_ep_status();
        }
        // the managed driver receives the data OUT stage with the SETUP packet
        if constexpr (not UDC_MANAGED_CTRL)
        {
            assert(false and "Invalid control buf received");
        }
    }
    ctrl_stage_failed(buf);
}

inline void udc_mac::ctrl_setup_received(::net_buf* buf)
{
    assert(udc_get_buf_info(buf)->ep == USB_CONTROL_EP_OUT);
    // the UDC driver might send a new setup packet without having processed or cleaned up
    // the last pending response, so it's done here instead
    ctrl_abort_data_in();

    if (buf->len != sizeof(request())) [[unlikely]]
    {
        // an invalid SETUP packet is delivered with a different length (e.g. 0),
        // don't replay the previous request from stale data
        LOG_ERR("invalid SETUP length %u, stalling EP", buf->len);
        return ctrl_stall(buf, direction::IN);
    }

    // new setup packet resets the stall status
    stall_flags_.clear(endpoint::address::control_out());
    stall_flags_.clear(endpoint::address::control_in());

    std::memcpy(&request(), buf->data, sizeof(request()));
    // use CONFIG_LOG_FUNC_NAME_PREFIX_DBG=n to hide callers
    LOG_DBG("CTRL EP setup: %02x %02x %04x %u", request().bmRequestType, request().bRequest,
            (uint16_t)request().wValue, (uint16_t)request().wLength);

    ::net_buf* next = nullptr;
    if constexpr (UDC_MANAGED_CTRL)
    {
        next = take_driver_stage_buf(buf);
        if (next == nullptr)
        {
            return; // stalled
        }
    }

    const auto xfer = control_ep_setup();
    if (xfer.stalled())
    {
        const bool control_write =
            (request().direction() == direction::OUT) and (request().wLength > 0);
        return ctrl_stall(next, control_write ? direction::OUT : direction::IN);
    }

    // the data stage is decided by the request: a control read's reply may be empty
    if (request().wLength == 0)
    {
        if constexpr (UDC_MANAGED_CTRL)
        {
            next->len = 0;
            next->size = 0;
        }
        // setting the address early
        if (addr_before_status(udc_caps(dev_)) and is_set_address_message()) [[unlikely]]
        {
            [[maybe_unused]] auto ret = udc_set_address(dev_, request().wValue.low_byte());
            assert(ret == 0 and "Failed to set address");
        }
        return ctrl_start_status_in(next);
    }
    if (request().direction() == direction::OUT)
    {
        return ctrl_start_data_out(next, xfer);
    }
    ctrl_start_data_in(next, xfer);
}

/// @brief  Only when the UDC driver manages the stages: frees the SETUP packet, and returns
///         the buffer for the next stage, or nullptr after stalling.
::net_buf* udc_mac::take_driver_stage_buf(::net_buf* setup)
{
    // pop the buf chain for the next stage(s), freeing the setup buf
    auto* next = net_buf_frag_del(nullptr, setup);

    if (request().direction() == usb::direction::IN)
    {
        // descriptors are fully assembled in control_buffer even if the host only requests
        // the "header", so instead of the UDC allocated buf, one pointing to the reply is used
        if (next)
        {
            net_buf_unref(next);
        }
        next = udc_ep_buf_alloc(dev_, endpoint::address::control_in(), 0);
        if (!next)
        {
            LOG_ERR("Control EP data cannot be allocated, stalling EP");
            ctrl_stall(nullptr, direction::IN);
            return nullptr;
        }
        next->flags |= NET_BUF_EXTERNAL_DATA;
        udc_get_buf_info(next)->data = true;
    }
    else if (next == nullptr)
    {
        // control OUT transfers are received in advance,
        // cannot provide new buffer afterwards
        LOG_ERR("Control OUT data couldn't be allocated, stalling EP");
        ctrl_stall(nullptr, direction::OUT);
    }
    return next;
}

/// @brief  Moves the data of the managed driver's data OUT stage buffers into @p t.
/// @return the status stage buffer that follows them
::net_buf* udc_mac::move_data_out(::net_buf* buf, usb::df::transfer t)
{
    while (buf)
    {
        // consume the buffer chunks into the destination
        auto size = std::min(t.size(), buf->len);
        if (t.data() != buf->data) [[likely]]
        {
            std::memcpy(t.data(), buf->data, size);
        }
        t = {t.data() + size, static_cast<decltype(t.size())>(t.size() - size)};

        buf = net_buf_frag_del(nullptr, buf);
        if (buf and udc_get_buf_info(buf)->status)
        {
            break;
        }
    }

    assert(t.empty());
    return buf;
}

/// @param  rx: the span of the control buffer to receive into
inline void udc_mac::ctrl_start_data_out(::net_buf* next, const usb::df::transfer& rx)
{
    if constexpr (UDC_MANAGED_CTRL)
    {
        // the data has been received in advance, it's copied into the control buffer
        const usb::df::transfer received{rx.data(), static_cast<uint16_t>(request().wLength)};
        next = move_data_out(next, received);
        ctrl_data_out_received(next, received);
    }
    else
    {
        // the control buffer, sized to whole packets, as Zephyr's own stack does:
        // DMA based UDC drivers rely on it, writing whole packets to the buffer
        ctrl_enqueue(ctrl_prepare_data_buf(direction::OUT, rx));
    }
}

void udc_mac::ctrl_data_out_received(::net_buf* next, const usb::df::transfer& received)
{
    if (control_ep_data(direction::OUT, received))
    {
        ctrl_start_status_in(next);
    }
    else
    {
        ctrl_stall(next, direction::IN);
    }
}

inline void udc_mac::ctrl_start_data_in(::net_buf* next, const usb::df::transfer& reply)
{
    if constexpr (UDC_MANAGED_CTRL)
    {
        // the driver runs the status OUT stage
        next->data = reply.data();
        next->__buf = next->data;
        next->len = reply.size();
        if (control_in_zlp(reply))
        {
            udc_ep_buf_set_zlp(next);
        }
        ctrl_enqueue(next);
    }
    else if (ctrl_enqueue(ctrl_prepare_data_buf(direction::IN, reply)) == 0)
    {
        // status OUT must be provided early
        ctrl_queue_status(direction::OUT);
    }
    else
    {
        ctrl_stall(nullptr, direction::IN);
    }
}

void udc_mac::ctrl_start_status_in(::net_buf* next)
{
    if constexpr (UDC_MANAGED_CTRL)
    {
        ctrl_enqueue(next);
    }
    else
    {
        ctrl_queue_status(direction::IN);
    }
}

inline void udc_mac::ctrl_stage_failed(::net_buf* buf)
{
    const auto& info = *udc_get_buf_info(buf);
    LOG_WRN("CTRL EP %x (stage %d) error: %d", info.ep,
            info.setup * 0 + info.data * 1 + info.status * 2, info.err);
    if constexpr (UDC_MANAGED_CTRL)
    {
        ctrl_release(buf);
    }
    else if (info.setup or
             (info.data and (endpoint::address(info.ep).direction() == direction::OUT)))
    {
        // the next SETUP packet would be received by the failed buffer: queue it again
        ctrl_queue_setup();
    }
}

/// @param  next: the buffer of the stage that's skipped (managed), it's freed
void udc_mac::ctrl_stall(::net_buf* next, direction dir)
{
    std::ignore = ep_set_stall(endpoint::address::control(dir));
    if constexpr (UDC_MANAGED_CTRL)
    {
        if (next)
        {
            net_buf_unref(next);
        }
    }
    else
    {
        ctrl_queue_setup();
    }
}

/// @brief  Only when the UDC driver manages the stages: drops a reply that is still queued.
void udc_mac::ctrl_abort_data_in()
{
    if constexpr (UDC_MANAGED_CTRL)
    {
        // when there's no effect, "ep 0x80 is not halted|disabled" will be logged
        std::ignore = udc_ep_dequeue(dev_, USB_CONTROL_EP_IN);
    }
}

int udc_mac::ctrl_enqueue(::net_buf* buf)
{
    // The FIFO links the buffers through net_buf::node, as the driver's queues do,
    // so a buffer must not be enqueued again until its completion is processed.
    if (is_ep_event_pending(buf)) [[unlikely]]
    {
        LOG_ERR("EP %x buf %p enqueued while its completion is pending", udc_get_buf_info(buf)->ep,
                (void*)buf);
        assert(false);
        return -EBUSY;
    }
    auto ret = udc_ep_enqueue(dev_, buf);
    if (ret != 0)
    {
        LOG_ERR("Failed to enqueue ep 0x%02x: %d", udc_get_buf_info(buf)->ep, ret);
    }
    return ret;
}

void udc_mac::ctrl_queue_setup()
{
    net_buf_reset(setup_buf_);
    ctrl_enqueue(setup_buf_);
}

/// @brief  Queues the status stage, then the buffer for the next SETUP packet.
void udc_mac::ctrl_queue_status(usb::direction dir)
{
    auto& info = *udc_get_buf_info(status_buf_);
    info.ep = endpoint::address::control(dir);
    net_buf_reset(status_buf_); // TODO: is this necessary?

    // a controller that acknowledges the status OUT stage by itself doesn't need the buffer
    const bool auto_ack = (dir == direction::OUT) and out_ack(udc_caps(dev_));
    if (not auto_ack and (ctrl_enqueue(status_buf_) != 0))
    {
        return ctrl_stall(nullptr, dir);
    }
    ctrl_queue_setup();
}

/// @brief  Points the data stage buffer to @p t, for the data stage in @p dir.
::net_buf* udc_mac::ctrl_prepare_data_buf(usb::direction dir, const usb::df::transfer& t)
{
    ctrl_buf_->data = t.empty() ? control_buffer().data() : t.data();
    ctrl_buf_->__buf = ctrl_buf_->data;
    ctrl_buf_->size = t.size();
    ctrl_buf_->len = (dir == direction::IN) ? t.size() : 0;
    auto& info = *udc_get_buf_info(ctrl_buf_);
    info.ep = endpoint::address::control(dir);
    info.zlp = (dir == direction::IN) and control_in_zlp(t);
    return ctrl_buf_;
}

void udc_mac::control_complete([[maybe_unused]] const message& msg, bool success)
{
    // SET_ADDRESS and TEST_MODE take effect after their status stage
    if (not success)
    {
        return;
    }
    if (is_set_address_message())
    {
        if (not addr_before_status(udc_caps(dev_)))
        {
            [[maybe_unused]] auto ret = udc_set_address(dev_, request().wValue.low_byte());
            assert(ret == 0 and "Failed to set address");
        }
    }
#if CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED
    else if (is_test_mode_message()) [[unlikely]]
    {
        [[maybe_unused]] auto ret = udc_test_mode(dev_, request().wIndex.high_byte(), false);
    }
#endif
}

//------------------------------------------------------------------------------------------------
// Data endpoints: open/close in the c2usb thread, transfers and stall from any thread,
// completions in the c2usb thread
//------------------------------------------------------------------------------------------------

void udc_mac::allocate_endpoints([[maybe_unused]] config::active_endpoint_view config,
                                 [[maybe_unused]] bool notify_sof)
{
    // the UDC driver reports SOF only when it's enabled at build time
    assert((IS_ENABLED(CONFIG_UDC_ENABLE_SOF) or not notify_sof) and
           "SOF notification is requested, but CONFIG_UDC_ENABLE_SOF is not enabled");
    // A data endpoint takes one buffer at a time (see ep_submit()). The control endpoint keeps
    // its SETUP, status and data stage buffers when c2usb runs the stages; when the driver does,
    // it keeps the control buffer, and a request holds the driver's SETUP, data and status ones.
    [[maybe_unused]] constexpr size_t ctrl_ep_bufs = UDC_MANAGED_CTRL ? 4 : 3;
    assert(CONFIG_UDC_BUF_COUNT >= (ctrl_ep_bufs + config.count()));
}

usb::df::ep_handle udc_mac::ep_open(const usb::df::config::endpoint& ep)
{
    auto ret = udc_ep_enable(dev_, ep.address(), std::bit_cast<uint8_t>(ep.bmAttributes),
                             ep.wMaxPacketSize, ep.bInterval);
    if (ret != 0)
    {
        return {};
    }

    stall_flags_.clear(ep.address());
    // Opened last, so that a sender sees the endpoint open only when it is.
    // The busy flag isn't touched: it belongs to a transfer of the previous opening that's still
    // being reported, or to a sender that is about to see the endpoint closed.
    open_flags_.test_and_set(ep.address());
    return ep_config_to_handle(ep);
}

usb::result udc_mac::ep_close(usb::df::ep_handle& eph)
{
    // the cancellation callbacks must run in the c2usb thread
    assert(in_usb_thread());
    auto addr = ep_handle_to_address(eph);
    if (not open_flags_.test(addr))
    {
        // called again from the cancellation callback
        return usb::result::ok;
    }

    // No new transfer can be started from here on, not even in the cancellation callbacks.
    // A sender that claimed the endpoint before either sees this, or its enqueue fails
    // on the disabled endpoint.
    open_flags_.clear(addr);
    auto result = c2usb::result(udc_ep_disable(dev_, addr));
    // Dequeue even when disabling failed, the driver must give the buffers back. The
    // cancellations are delivered while the handle is still valid, so the function can tell
    // which endpoint they belong to.
    auto dequeue_result = abort_ep_transfers(addr);
    if (result == usb::result::ok)
    {
        result = dequeue_result;
    }

    // The busy flag is left alone: it belongs to the reported transfers, which cleared it,
    // or to a sender that releases it when it sees the endpoint closed.
    eph = {};
    return result;
}

usb::result udc_mac::ep_send(const usb::df::transfer& xfer)
{
    return ep_transfer(xfer, direction::IN);
}

usb::result udc_mac::ep_receive(const usb::df::transfer& xfer)
{
    return ep_transfer(xfer, direction::OUT);
}

usb::result udc_mac::ep_transfer(const transfer& xfer, usb::direction dir)
{
    auto addr = ep_handle_to_address(xfer.endpoint());
    assert(addr.direction() == dir);

    // Claim first, then check that the endpoint is open. ep_close() clears the open flag before
    // it disables and dequeues the endpoint, so either this check fails, or the enqueue does.
    if (busy_flags_.test_and_set(addr))
    {
        return result::device_or_resource_busy;
    }
    if (not open_flags_.test(addr) or not ep_handle_current(xfer.endpoint()))
    {
        // the endpoint is closed or closing (e.g. called from its cancellation callback),
        // or the handle belongs to a previous configuration
        busy_flags_.clear(addr);
        return result::connection_reset;
    }
    auto result = ep_submit(xfer, dir);
    if (result != usb::result::ok)
    {
        busy_flags_.clear(addr);
    }
    return result;
}

inline usb::result udc_mac::ep_submit(const transfer& xfer, usb::direction dir)
{
    auto addr = ep_handle_to_address(xfer.endpoint());
    // Each transfer has its own buffer, so nothing that a sender uses can be freed under it by
    // a configuration change. A zero-sized buffer only takes a header from the pool.
    auto* buf = udc_ep_buf_alloc(dev_, addr, 0);
    if (buf == nullptr) [[unlikely]]
    {
        return result::not_enough_memory;
    }
    buf->flags |= NET_BUF_EXTERNAL_DATA;
    buf->data = xfer.data();
    buf->__buf = buf->data;
    buf->size = xfer.size();
    buf->len = dir == direction::OUT ? 0 : xfer.size();
    // the handle comes back with the completion, to tell a stale transfer apart
    udc_get_buf_info(buf)->owner =
        // NOLINTNEXTLINE(performance-no-int-to-ptr): the buffer only carries it, as a void*
        reinterpret_cast<void*>(static_cast<uintptr_t>(static_cast<uint8_t>(xfer.endpoint())));
    auto ret = udc_ep_enqueue(dev_, buf);
    if (ret != 0)
    {
        net_buf_unref(buf);
    }
    return usb::result(ret);
}

void udc_mac::complete_ep_transfer(::net_buf* buf, usb::df::transfer::outcome result)
{
    const auto& info = *udc_get_buf_info(buf);
    endpoint::address addr{info.ep};
    // the handle the transfer was submitted with, a stale one is dropped by the mac
    auto eph = create_ep_handle(static_cast<uint8_t>(reinterpret_cast<uintptr_t>(info.owner)));
    // the received length of OUT, the requested length of IN transfers
    auto xfer = addr.direction() == direction::OUT ? transfer(buf->data, buf->len, result, eph)
                                                   : transfer(buf->__buf, buf->size, result, eph);
    // Free the buffer and end the claim before the callback, which may submit the next
    // transfer: an endpoint never needs more than one buffer from the pool.
    net_buf_unref(buf);
    busy_flags_.clear(addr);
    ep_transfer_complete(addr, xfer);
}

usb::result udc_mac::ep_cancel(usb::df::ep_handle eph)
{
    if (not ep_handle_current(eph))
    {
        // the handle belongs to a previous configuration, its endpoint may be reopened
        return result::connection_reset;
    }
    auto addr = ep_handle_to_address(eph);
    if (not in_usb_thread())
    {
        // The c2usb thread might be processing a completion of this endpoint, popped from the
        // FIFO and not delivered yet, and the callbacks must run in that thread. So another
        // thread only aborts the transfer: the driver reports it in the FIFO, and the c2usb
        // thread delivers the cancellation, or the completion if the transfer finished first.
        return usb::result(udc_ep_dequeue(dev_, addr));
    }
    // in the c2usb thread the cancellation is delivered before returning
    return abort_ep_transfers(addr);
}

usb::result udc_mac::abort_ep_transfers(endpoint::address addr)
{
    // Only the c2usb thread consumes the FIFO, so no transfer of this endpoint is in flight
    // between the FIFO and its callback.
    assert(in_usb_thread());

    // udc_ep_dequeue() reports the aborted transfers before it returns
    auto result = usb::result(udc_ep_dequeue(dev_, addr));
    ::zephyr::slist cancelled;
    take_ep_events(addr, cancelled);
    // If nothing is reported, the endpoint is idle, or its transfer is still pending when the
    // dequeue failed. A set busy flag doesn't tell more: it may belong to a sender on another
    // thread that is about to enqueue (and fails to, if the endpoint is being closed).
    // A driver that doesn't report the aborted transfer leaves its buffer and the busy flag
    // with the transfer, until a later report frees them.

    // Each completion frees the endpoint for a new transfer, also in the cancellation callbacks
    // (unless it's being closed).
    while (auto* node = cancelled.pop_front())
    {
        // TODO: a transfer whose completion was queued before the cancellation is reported
        // as cancelled as well, even if it succeeded. Reconsider reporting its actual result.
        complete_ep_transfer(to_buf(node), transfer::outcome::CANCELLED);
    }
    return result;
}

bool udc_mac::ep_is_stalled(usb::df::ep_handle eph) const
{
    return stall_flags_.test(ep_handle_to_address(eph));
}

usb::result udc_mac::ep_change_stall(usb::df::ep_handle eph, bool stall)
{
    if (not ep_handle_current(eph))
    {
        // the handle belongs to a previous configuration, its endpoint may be reopened
        return result::connection_reset;
    }
    auto addr = ep_handle_to_address(eph);
    return stall ? ep_set_stall(addr) : ep_clear_stall(addr);
}

/// @brief  Also used for the control endpoint.
usb::result udc_mac::ep_set_stall(endpoint::address addr)
{
    if ((addr.number() != 0) and busy_flags_.test(addr))
    {
        // stall shall abort any pending transfer
        // (dequeue first, as some UDC drivers clear the halted state on dequeue)
        std::ignore = udc_ep_dequeue(dev_, addr);
    }
    auto ret = udc_ep_set_halt(dev_, addr);
    if (ret == 0)
    {
        stall_flags_.test_and_set(addr);
    }
    return usb::result(ret);
}

inline usb::result udc_mac::ep_clear_stall(endpoint::address addr)
{
    auto ret = udc_ep_clear_halt(dev_, addr);
    if (ret == 0)
    {
        stall_flags_.clear(addr);
    }
    return usb::result(ret);
}

//------------------------------------------------------------------------------------------------
// Device properties and requests
//------------------------------------------------------------------------------------------------

usb::speed udc_mac::speed() const
{
    switch (udc_device_speed(dev_))
    {
    case UDC_BUS_SPEED_FS:
        return usb::speed::FULL;
    case UDC_BUS_SPEED_HS:
        return usb::speed::HIGH;
    case UDC_BUS_SPEED_SS:
        // TODO
    default:
        return usb::speed::NONE;
    }
}

uint16_t udc_mac::control_ep_max_packet_size(usb::speed speed) const
{
    switch (speed)
    {
    case usb::speed::FULL:
        return static_cast<uint16_t>(8U << static_cast<unsigned>(mps0(udc_caps(dev_))));
    default:
        return mac::control_ep_max_packet_size(speed);
    }
}

usb::result udc_mac::signal_remote_wakeup()
{
    // udc_caps().rwup isn't checked, udc_host_wakeup()'s result is returned
    return usb::result(udc_host_wakeup(dev_));
}

bool udc_mac::setup_test_mode(uint8_t mode_selector)
{
    auto ret = udc_test_mode(dev_, mode_selector, true);
    return ret == 0;
}

} // namespace usb::df::zephyr
// NOLINTEND(cppcoreguidelines-pro-type-union-access)
