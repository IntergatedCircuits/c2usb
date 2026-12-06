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
#include <ranges>
#include <span>
#include <tuple>
#include <utility>
#include "c2usb.hpp"
#include "compatibility_helper.hpp"
#include "usb/base.hpp"
#include "usb/control.hpp"
#include "usb/df/config.hpp"
#include "usb/df/mac.hpp"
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
UDC_CAPS_FLAG(bool, rwup, false)
UDC_CAPS_FLAG(bool, out_ack, false)
UDC_CAPS_FLAG(int, mps0, 3)

namespace usb::df::zephyr
{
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

// https://github.com/zephyrproject-rtos/zephyr/pull/103493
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

static void set_ctrl_stage(::net_buf* buf, control::stage stage)
{
    auto& info = *udc_get_buf_info(buf);
    info.setup = (stage == control::stage::SETUP);
    info.data = (stage == control::stage::DATA);
    info.status = (stage == control::stage::STATUS);
}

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

udc_mac::udc_mac(const ::device* dev, size_t ctrl_ep_buf_size)
    : udc_mac(dev, ctrl_ep_buf_size, initial_power_state(dev))
{}

udc_mac::udc_mac(const ::device* dev, size_t ctrl_ep_buf_size, usb::power::state power_state)
    : mac(power_state), dev_(dev)
{
    if constexpr (not UDC_MANAGED_CTRL)
    {
        size_t ctrl_ep_min_rx = udc_mac::control_ep_max_packet_size(speed::HIGH);

        setup_buf_ = udc_ep_buf_alloc(dev_, endpoint::address::control_out(), ctrl_ep_min_rx);
        assert(setup_buf_ != nullptr);
        set_ctrl_stage(setup_buf_, control::stage::SETUP);

        status_buf_ = udc_ep_buf_alloc(dev_, endpoint::address::control_out(), ctrl_ep_min_rx);
        assert(status_buf_ != nullptr);
        set_ctrl_stage(status_buf_, control::stage::STATUS);

        // TODO: size this according to worst case endpoint usage
        constexpr size_t buf_pool_reserve = sizeof(void*) * 15 * 2;
        ctrl_ep_buf_size =
            CONFIG_UDC_BUF_POOL_SIZE - setup_buf_->size - status_buf_->size - buf_pool_reserve;
    }
    // permanently allocate a buffer for control IN endpoint
    ctrl_buf_ = udc_ep_buf_alloc(dev_, endpoint::address::control_in(), ctrl_ep_buf_size);
    assert(ctrl_buf_ != nullptr);
    if constexpr (not UDC_MANAGED_CTRL)
    {
        set_ctrl_stage(ctrl_buf_, control::stage::DATA);
    }
    set_control_buffer(std::span<uint8_t>(ctrl_buf_->data, ctrl_buf_->size));

    register_slot(power_state);
}

void udc_mac::register_slot(usb::power::state power_state)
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

void udc_mac::unregister_slot()
{
    events().clear((evt::LEVELS | evt::DETACHED | evt::EDGES) << slot_shift());
    udc_mac* expected = this;
    [[maybe_unused]] bool removed = mac_slots[slot_].compare_exchange_strong(expected, nullptr);
    assert(removed);
}

udc_mac::~udc_mac()
{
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

int udc_mac::push_ep_event(::net_buf* buf)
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

size_t udc_mac::take_ep_events(endpoint::address addr, ::zephyr::slist& dest)
{
    const ::zephyr::critical_section cs{fifo_lock_};
    return ep_fifo_.splice_if(
        dest, [this, addr](::zephyr::slist::node& node)
        { return (&node != &reset_marker_) and (udc_get_buf_info(to_buf(&node))->ep == addr); });
}

bool udc_mac::is_ep_event_pending(::net_buf* buf)
{
    const ::zephyr::critical_section cs{fifo_lock_};
    return ep_fifo_.contains(buf->node);
}

void udc_mac::discard_ep_event(::net_buf* buf)
{
    // control buffers are allocated by the driver, or the frozen ones of c2usb,
    // other endpoints' buffers are kept for the next transfer
    if constexpr (UDC_MANAGED_CTRL)
    {
        if (endpoint::address(udc_get_buf_info(buf)->ep).number() == 0)
        {
            net_buf_unref(buf);
        }
    }
}

void udc_mac::discard_ep_events()
{
    while (true)
    {
        uint8_t resets = 0;
        auto* buf = pop_ep_event(resets);
        if (buf != nullptr)
        {
            discard_ep_event(buf);
        }
        else if (resets != 0)
        {
            // a reset event
        }
        else
        {
            // event list is empty
            return;
        }
    }
}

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

void udc_mac::process_resets(uint8_t resets)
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
        if (auto ret = udc_set_address(dev_, 0); ret != 0)
        {
            assert(ret == 0);
        }
        // control endpoints are opened in udc_init

        if constexpr (UDC_MANAGED_CTRL)
        {
            // clear leftover pending ctrl data
            std::ignore = udc_ep_dequeue(dev_, USB_CONTROL_EP_IN);
        }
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

int udc_mac::enqueue(::net_buf* buf)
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
    if ((ret != 0) and (endpoint::address(udc_get_buf_info(buf)->ep).number() == 0))
    {
        LOG_ERR("Failed to enqueue ep 0x%02x: %d", udc_get_buf_info(buf)->ep, ret);
    }
    return ret;
}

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

void udc_mac::disable()
{
    [[maybe_unused]] auto ret = udc_disable(dev_);
    assert(ret == 0 and "Failed to disable UDC");
}

void udc_mac::enable()
{
    if constexpr (not UDC_MANAGED_CTRL)
    {
        bool start_setup = udc_ep_queue_is_empty(dev_, USB_CONTROL_EP_OUT);

        [[maybe_unused]] auto ret = udc_enable(dev_);
        assert(ret == 0 and "Failed to enable UDC");

        if (start_setup)
        {
            ctrl_setup();
        }
    }
    else
    {
        [[maybe_unused]] auto ret = udc_enable(dev_);
        assert(ret == 0 and "Failed to enable UDC");
    }
}

void udc_mac::update_attachment()
{
    assert(in_usb_thread());
    // without VBUS the device stays detached, it's attached when VBUS is reported
    const bool attach = active() and (power_state() != power::state::L3_OFF);
    if (attach != udc_is_enabled(dev_))
    {
        if (attach)
        {
            enable();
        }
        else
        {
            disable();
            // Without the pull-up the host sees a disconnect, and the controller is off, so no
            // bus event reports it. A detached device is suspended, the caller applies it.
            post_bus_levels(evt::SUSPENDED, evt::SUSPENDED, false);
        }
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

usb::result udc_mac::signal_remote_wakeup()
{
#if 0
    if (!rwup(udc_caps(dev_)))
    {
        return usb::result::operation_not_supported;
    }
#endif
    return usb::result(udc_host_wakeup(dev_));
}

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

void udc_mac::ctrl_stall(net_buf* buf, direction dir)
{
    auto addr = endpoint::address::control(dir);
    [[maybe_unused]] auto ret = ep_set_stall(addr);

    if constexpr (UDC_MANAGED_CTRL)
    {
        if (buf)
        {
            net_buf_unref(buf);
        }
    }
    else
    {
        ctrl_setup();
    }
}

bool udc_mac::is_in_control_buffer(const uint8_t* data, size_t size)
{
    auto begin = reinterpret_cast<uintptr_t>(control_buffer().data());
    auto addr = reinterpret_cast<uintptr_t>(data);
    return (addr >= begin) and ((addr - begin) <= control_buffer_capacity()) and
           (size <= (control_buffer_capacity() - (addr - begin)));
}

net_buf* udc_mac::move_data_out(net_buf* buf, usb::df::transfer t)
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

// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
void udc_mac::process_ctrl_ep_event(net_buf* buf, const udc_buf_info& info)
{
    endpoint::address addr{info.ep};

    // control bufs are allocated by the UDC driver
    // so they must be freed
    if (info.setup)
    {
        // the UDC driver might send a new setup packet without having
        // processed or cleaned up the last pending response
        // so we try to do that here instead
        // when there's no effect, "ep 0x80 is not halted|disabled" will be logged
        udc_ep_dequeue(dev_, USB_CONTROL_EP_IN);

        assert(info.ep == USB_CONTROL_EP_OUT);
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

        // pop the buf chain for the next stage(s), freeing the setup buf
        buf = net_buf_frag_del(nullptr, buf);

        if (request().direction() == usb::direction::IN)
        {
            // descriptors are fully assembled in control_buffer even if the host only requests
            // the "header", so instead of the UDC allocated buf, use the ctrl_buf_'s buffer
            if (buf)
            {
                net_buf_unref(buf);
            }

            buf = udc_ep_buf_alloc(dev_, endpoint::address::control_in(), 0);
            if (!buf)
            {
                LOG_ERR("Control EP data cannot be allocated, stalling EP");
                return ctrl_stall(buf, direction::IN);
            }
            buf->flags |= NET_BUF_EXTERNAL_DATA;
            auto& new_info = *udc_get_buf_info(buf);
            new_info.data = true;
        }
        else if (buf == nullptr)
        {
            // control OUT transfers are received in advance,
            // cannot provide new buffer afterwards
            LOG_ERR("Control OUT data couldn't be allocated, stalling EP");
            return ctrl_stall(buf, direction::OUT);
        }

        // step 1. setup stage
        auto transfer = control_ep_setup();
        if (transfer.stalled())
        {
            return ctrl_stall(buf, request().direction() == direction::OUT and request().wLength
                                       ? direction::OUT
                                       : direction::IN);
        }

        // step 2. data stage
        if (transfer.size() > 0)
        {
            if (request().direction() == direction::OUT)
            {
                // the data has been received in advance
                buf = move_data_out(buf, transfer);
                if (!control_ep_data(direction::OUT, transfer))
                {
                    return ctrl_stall(buf, direction::IN);
                }
            }
            else // direction::IN
            {
                buf->data = transfer.data();
                buf->__buf = buf->data;
                buf->len = transfer.size();
                if (control_in_zlp(transfer))
                {
                    udc_ep_buf_set_zlp(buf);
                }
            }
        }
        else // no data -> status stage
        {
            buf->len = 0;
            buf->size = 0;

            // setting the address early
            if (addr_before_status(udc_caps(dev_)) and is_set_address_message()) [[unlikely]]
            {
                [[maybe_unused]] auto ret = udc_set_address(dev_, request().wValue.low_byte());
                assert(ret == 0);
            }
        }

        enqueue(buf);
    }
    else if (info.status and (info.err == 0))
    {
        // status IN complete
        net_buf_unref(buf);

        // timely address setting
        if (is_set_address_message())
        {
            if (not addr_before_status(udc_caps(dev_)))
            {
                [[maybe_unused]] auto ret = udc_set_address(dev_, request().wValue.low_byte());
                assert(ret == 0);
            }
        }
#if CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED
        else if (is_test_mode_message()) [[unlikely]]
        {
            [[maybe_unused]] auto ret = udc_test_mode(dev_, request().wValue.high_byte(), false);
        }
#endif
    }
    else
    {
        net_buf_unref(buf);
        LOG_WRN("CTRL EP %x (stage %d) error: %d", info.ep,
                info.setup * 0 + info.data * 1 + info.status * 2, info.err);
    }
}
void udc_mac::ctrl_setup()
{
    net_buf_reset(setup_buf_);
    enqueue(setup_buf_);
}

void udc_mac::ctrl_status(usb::direction dir)
{
    auto& info = *udc_get_buf_info(status_buf_);
    info.ep = endpoint::address::control(dir);
    net_buf_reset(status_buf_); // TODO: is this necessary?

    if (dir == direction::OUT and out_ack(udc_caps(dev_))) [[unlikely]]
    {
        // auto acknowledge status OUT
    }
    else if (enqueue(status_buf_) != 0)
    {
        return ctrl_stall(nullptr, dir);
    }
    ctrl_setup();
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
void udc_mac::process_ctrl_ep(net_buf* buf, const udc_buf_info& info)
{
    direction dir = endpoint::address(info.ep).direction();

    if (info.err)
    {
        LOG_WRN("CTRL EP %x (stage %d) error: %d", info.ep,
                info.setup * 0 + info.data * 1 + info.status * 2, info.err);

        if (info.setup or (info.data and (dir == direction::OUT)))
        {
            ctrl_setup();
        }
        return;
    }

    if (info.setup)
    {
        assert(info.ep == USB_CONTROL_EP_OUT);
        if (buf->len != sizeof(request())) [[unlikely]]
        {
            // an invalid SETUP packet is delivered with a different length (e.g. 0),
            // don't replay the previous request from stale data
            LOG_ERR("invalid SETUP length %u, stalling EP", buf->len);
            return ctrl_stall(nullptr, direction::IN);
        }

        // new setup packet resets the stall status
        stall_flags_.clear(endpoint::address::control_out());
        stall_flags_.clear(endpoint::address::control_in());

        std::memcpy(&request(), buf->data, sizeof(request()));
        // use CONFIG_LOG_FUNC_NAME_PREFIX_DBG=n to hide callers
        LOG_DBG("CTRL EP setup: %02x %02x %04x %u", request().bmRequestType, request().bRequest,
                (uint16_t)request().wValue, (uint16_t)request().wLength);

        auto transfer = control_ep_setup();
        if (transfer.stalled())
        {
            return ctrl_stall(nullptr, request().direction() == direction::OUT and request().wLength
                                           ? direction::OUT
                                           : direction::IN);
        }

        // initiate DATA stage
        if (transfer.size() > 0)
        {
            auto& data_info = *udc_get_buf_info(ctrl_buf_);
            ctrl_buf_->data = transfer.data();
            ctrl_buf_->__buf = ctrl_buf_->data;

            if (request().direction() == direction::OUT)
            {
                // Zephyr's own stack always rounds the control OUT buffer up to bMaxPacketSize0,
                // and DMA based UDC drivers rely on it, writing whole packets to the buffer.
                // When the target isn't sized to whole packets, receive into the control buffer
                // and copy the bounded length out when the DATA stage completes.
                // the speed is known during control transfers
                // NOLINTNEXTLINE(clang-analyzer-core.DivideZero)
                size_t rx_size = ROUND_UP(transfer.size(), control_ep_max_packet_size(speed()));
                if (rx_size != transfer.size() and
                    not is_in_control_buffer(transfer.data(), rx_size))
                {
                    if (rx_size > control_buffer_capacity()) [[unlikely]]
                    {
                        LOG_ERR("Control OUT data %u doesn't fit control buffer, stalling EP",
                                transfer.size());
                        return ctrl_stall(nullptr, direction::OUT);
                    }
                    ctrl_buf_->data = control_buffer().data();
                    ctrl_buf_->__buf = ctrl_buf_->data;
                }
                ctrl_buf_->size = rx_size;
                ctrl_buf_->len = 0;
                data_info.ep = endpoint::address::control_out();
                data_info.zlp = false;

                enqueue(ctrl_buf_);
            }
            else // direction::IN
            {
                ctrl_buf_->size = transfer.size();
                ctrl_buf_->len = transfer.size();
                data_info.ep = endpoint::address::control_in();
                data_info.zlp = control_in_zlp(transfer);

                enqueue(ctrl_buf_) == 0
                    ? ctrl_status(direction::OUT) // status OUT must be provided early
                    : ctrl_stall(nullptr, direction::IN);
            }
        }
        else // no DATA -> initiate STATUS IN stage
        {
            // setting the address early
            if (addr_before_status(udc_caps(dev_)) and is_set_address_message()) [[unlikely]]
            {
                [[maybe_unused]] auto ret = udc_set_address(dev_, request().wValue.low_byte());
                assert(ret == 0 and "Failed to set address");
            }

            ctrl_status(direction::IN);
        }
    }
    else if (info.data)
    {
        if (request().direction() == direction::OUT)
        {
            // the received length is bounded by the target, not by the (rounded up) buffer size
            auto target = control_ep_transfer();
            auto len = std::min<size_t>(buf->len, target.size());
            if (buf->data != target.data())
            {
                std::memcpy(target.data(), buf->data, len);
            }
            bool ok = control_ep_data(
                dir, {target.data(), static_cast<usb::df::transfer::size_type>(len)});
            return ok ? ctrl_status(direction::IN) // initiate STATUS IN stage / stall
                      : ctrl_stall(nullptr, direction::IN);
        }

        // status OUT was provided early
        [[maybe_unused]] bool ok = control_ep_data(dir, {buf->data, buf->len});
        assert(ok and "DATA IN stage rejected");
    }
    else if (info.status)
    {
        // timely address setting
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
            [[maybe_unused]] auto ret = udc_test_mode(dev_, request().wValue.high_byte(), false);
        }
#endif
    }
    else
    {
        assert(false and "Invalid control buf received");
    }
}

void udc_mac::process_ep_event(net_buf* buf)
{
    auto& info = *udc_get_buf_info(buf);
    endpoint::address addr{info.ep};
    if (addr.number() == 0)
    {
        if constexpr (UDC_MANAGED_CTRL)
        {
            process_ctrl_ep_event(buf, info);
        }
        else
        {
            process_ctrl_ep(buf, info);
        }
    }
    else
    {
        auto eph = ep_buf_to_handle(buf);
        if (not eph.valid()) [[unlikely]]
        {
            assert(ep_bufs_.empty()); // a net_buf was issued out of c2usb scope
            return;
        }
        if (info.owner == nullptr) [[unlikely]]
        {
            // closing the endpoint delivered the cancellation already
            LOG_WRN("EP %x completion reported after closing", info.ep);
            return;
        }
        busy_flags_.clear(addr);

        if (info.err == -ECONNABORTED)
        {
            // dequeued by a stall, or by a cancellation from another thread
            LOG_DBG("EP %x transfer aborted", info.ep);
        }
        else if (info.err != 0)
        {
            LOG_ERR("EP %x error:%d", info.ep, info.err);
        }
        complete_ep_transfer(
            buf, eph, info.err == 0 ? transfer::outcome::SUCCESS : transfer::outcome::CANCELLED);
    }
}

void udc_mac::complete_ep_transfer(const ::net_buf* buf, usb::df::ep_handle eph,
                                   usb::df::transfer::outcome result) const
{
    endpoint::address addr{udc_get_buf_info(buf)->ep};
    // the received length of OUT, the requested length of IN transfers
    ep_transfer_complete(addr, addr.direction() == direction::OUT
                                   ? transfer(buf->data, buf->len, result, eph)
                                   : transfer(buf->__buf, buf->size, result, eph));
}

void udc_mac::allocate_endpoints(config::active_endpoint_view config,
                                 [[maybe_unused]] bool notify_sof)
{
    // UDC driver uses build-time SOF notification configuration
    if (not IS_ENABLED(CONFIG_UDC_ENABLE_SOF) and notify_sof)
    {
        LOG_ERR("SOF notification is requested, but CONFIG_UDC_ENABLE_SOF is not enabled");
    }
    // first clean up the previous allocation
    for (auto* buf : std::views::reverse(ep_bufs_))
    {
#ifndef NDEBUG
        {
            // closing the endpoints took their transfers, this is only a safety net
            const ::zephyr::critical_section cs{fifo_lock_};
            [[maybe_unused]] bool linked = ep_fifo_.remove(buf->node);
            assert(not linked);
        }
#endif
        if (buf == ep_bufs_.front())
        {
            // restore allocated pointer so it can be freed
            buf->flags &= ~NET_BUF_EXTERNAL_DATA;
            buf->__buf = reinterpret_cast<uint8_t*>(ep_bufs_.data());
        }
        [[maybe_unused]] auto ret = udc_ep_buf_free(dev_, buf);
        assert(ret == 0);
    }
    ep_bufs_ = {};

    // allocate new buffers
    auto ep_bufs_count = config.count();
    if (ep_bufs_count == 0)
    {
        return;
    }
    [[maybe_unused]] constexpr size_t ctrl_ep_buf_demand = 4; // 2 * (setup + data)
    assert(CONFIG_UDC_BUF_COUNT >= (ctrl_ep_buf_demand + ep_bufs_count));

    // abuse the buffer pool to allocate the pointer array storage
    // on the first buffer
    size_t alloc_size = ep_bufs_count * sizeof(void*);
    static_assert(alignof(decltype(::net_buf::__buf)) == alignof(void*));
    size_t ep_index = 0;
    for (const auto& ep : config)
    {
        auto* buf = udc_ep_buf_alloc(dev_, ep.address(), alloc_size);
        assert(buf != nullptr);
        buf->flags |= NET_BUF_EXTERNAL_DATA;

        if (alloc_size != 0)
        {
            ep_bufs_ = {reinterpret_cast<::net_buf**>(buf->__buf), ep_bufs_count};
            alloc_size = 0;
        }

        // save each buf pointer
        ep_bufs_[ep_index] = buf;
        ep_index++;
    }
}

usb::df::ep_handle udc_mac::ep_address_to_handle(endpoint::address addr) const
{
    for (size_t i = 0; i < ep_bufs_.size(); ++i)
    {
        if (udc_get_buf_info(ep_bufs_[i])->ep == addr)
        {
            return create_ep_handle(static_cast<uint8_t>(i + 1));
        }
    }
    return {};
}

usb::df::ep_handle udc_mac::ep_config_to_handle(const config::endpoint& ep) const
{
    return ep_address_to_handle(ep.address());
}

::net_buf* const& udc_mac::ep_handle_to_buf(ep_handle eph) const
{
    assert((eph != ep_handle()) and (size_t(eph) <= ep_bufs_.size()));
    return ep_bufs_[eph - 1];
}

usb::endpoint::address udc_mac::ep_handle_to_address(ep_handle eph) const
{
    return endpoint::address(udc_get_buf_info(ep_handle_to_buf(eph))->ep);
}

usb::df::ep_handle udc_mac::ep_buf_to_handle(const ::net_buf* buf) const
{
    for (size_t i = 0; i < ep_bufs_.size(); ++i)
    {
        if (ep_bufs_[i] == buf)
        {
            return create_ep_handle(static_cast<uint8_t>(i + 1));
        }
    }
    return {};
}

usb::df::ep_handle udc_mac::ep_open(const usb::df::config::endpoint& ep)
{
    auto ret = udc_ep_enable(dev_, ep.address(), std::bit_cast<uint8_t>(ep.bmAttributes),
                             ep.wMaxPacketSize, ep.bInterval);
    if (ret != 0)
    {
        return {};
    }

    auto eph = ep_address_to_handle(ep.address());
    auto& info = *udc_get_buf_info(ep_handle_to_buf(eph));
    assert(info.owner == nullptr);
    info.owner = (void*)(&ep);
    busy_flags_.clear(ep.address());
    stall_flags_.clear(ep.address());
    return eph;
}

usb::result udc_mac::ep_transfer(const transfer& xfer, usb::direction dir)
{
    auto* buf = ep_handle_to_buf(xfer.endpoint());
    assert(buf != nullptr);
    auto& info = *udc_get_buf_info(buf);
    if (info.owner == nullptr)
    {
        // the endpoint is closed, or closing: called from its cancellation callback
        return result::connection_reset;
    }
    auto addr = endpoint::address(info.ep);

    if ((dir == direction::IN) and (power_state() != power::state::L0_ON))
    {
        return result::network_down;
    }
    if (busy_flags_.test_and_set(addr))
    {
        return result::device_or_resource_busy;
    }

    buf->data = xfer.data();
    buf->__buf = buf->data;
    buf->size = xfer.size();
    buf->len = dir == direction::OUT ? 0 : xfer.size();
    auto ret = enqueue(buf);
    if (ret != 0)
    {
        busy_flags_.clear(addr);
    }
    return usb::result(ret);
}

usb::result udc_mac::ep_send(const usb::df::transfer& xfer)
{
    return ep_transfer(xfer, direction::IN);
}

usb::result udc_mac::ep_receive(const usb::df::transfer& xfer)
{
    return ep_transfer(xfer, direction::OUT);
}

usb::result udc_mac::abort_ep_transfers(endpoint::address addr)
{
    // Only the c2usb thread consumes the FIFO, so no transfer of this endpoint is in flight
    // between the FIFO and its callback.
    assert(in_usb_thread());
    const bool busy = busy_flags_.test(addr);

    // udc_ep_dequeue() reports the aborted transfers before it returns
    auto result = usb::result(udc_ep_dequeue(dev_, addr));
    ::zephyr::slist cancelled;
    take_ep_events(addr, cancelled);
    if (cancelled.empty())
    {
        // The endpoint is idle, or its transfer is still pending when the dequeue failed.
        // A driver that doesn't report the aborted transfer leaves nothing that can be done
        // safely: the buffer might still be in its queue, or its report might come later.
        if (busy and (result == usb::result::ok)) [[unlikely]]
        {
            LOG_ERR("EP %x aborted transfer wasn't reported by the driver", uint8_t(addr));
            assert(false);
        }
        return result;
    }

    // The endpoint is free for a new transfer, also in the cancellation callbacks
    // (unless it's being closed).
    busy_flags_.clear(addr);
    while (auto* node = cancelled.pop_front())
    {
        auto* buf = to_buf(node);
        // TODO: a transfer whose completion was queued before the cancellation is reported
        // as cancelled as well, even if it succeeded. Reconsider reporting its actual result.
        complete_ep_transfer(buf, ep_buf_to_handle(buf), transfer::outcome::CANCELLED);
    }
    return result;
}

usb::result udc_mac::ep_close(usb::df::ep_handle& eph)
{
    // the cancellation callbacks must run in the c2usb thread
    assert(in_usb_thread());
    auto& info = *udc_get_buf_info(ep_handle_to_buf(eph));
    if (info.owner == nullptr)
    {
        // called again from the cancellation callback
        return usb::result::ok;
    }
    auto addr = endpoint::address(info.ep);

    // no new transfer can be started from here on, not even in the cancellation callbacks
    info.owner = nullptr;
    auto result = c2usb::result(udc_ep_disable(dev_, addr));
    // Dequeue even when disabling failed, the driver must give the buffer back before it is
    // freed. The cancellations are delivered while the handle is still valid, so the function
    // can tell which endpoint they belong to.
    auto dequeue_result = abort_ep_transfers(addr);
    if (result == usb::result::ok)
    {
        result = dequeue_result;
    }

    // the endpoint is gone, even if the driver didn't report its transfer
    busy_flags_.clear(addr);
    eph = {};
    return result;
}

usb::result udc_mac::ep_cancel(usb::df::ep_handle eph)
{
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

usb::result udc_mac::ep_clear_stall(endpoint::address addr)
{
    auto ret = udc_ep_clear_halt(dev_, addr);
    if (ret == 0)
    {
        stall_flags_.clear(addr);
    }
    return usb::result(ret);
}

bool udc_mac::ep_is_stalled(usb::df::ep_handle eph) const
{
    return stall_flags_.test(ep_handle_to_address(eph));
}

usb::result udc_mac::ep_change_stall(usb::df::ep_handle eph, bool stall)
{
    auto addr = ep_handle_to_address(eph);
    if (stall)
    {
        return ep_set_stall(addr);
    }

    return ep_clear_stall(addr);
}

bool udc_mac::setup_test_mode(uint8_t mode_selector)
{
    auto ret = udc_test_mode(dev_, mode_selector, true);
    return ret == 0;
}

} // namespace usb::df::zephyr
// NOLINTEND(cppcoreguidelines-pro-type-union-access)
