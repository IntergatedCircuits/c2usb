// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <new>
#include <ranges>
#include "usb/class/cdc_ncm_ntb.hpp"
#include "usb/df/class/cdc.hpp"
#include "usb/df/stream/bulk.hpp"
#include "usb/df/stream/bulk_in.hpp"
#include "usb/df/stream/bulk_out.hpp"

// vendor headers (e.g. STM32 CMSIS) may define this as a peripheral instance macro
#pragma push_macro("USB")
#undef USB

namespace usb::df::cdc::ncm
{
class function;

/// @brief  The notifications to the host. Connecting sends both, back to back in one transfer.
///         Disconnecting sends the connection notification only, from the start of the memory, as
///         transfers have to start aligned: it replaces the header of @ref speed_change then.
struct notifications
{
    usb::cdc::notification::speed_change speed_change{0};
    usb::cdc::notification::header connection{usb::cdc::notification::code::NETWORK_CONNECTION};
};

/// @brief  The memory that the function's transfers use. It must outlive the function, and each
///         function needs its own. It may be in uninitialized memory, such as Zephyr's `__nocache`.
/// @tparam IN_NTB_SIZE: bytes per IN NTB, a multiple of @ref c2usb::USB_TRANSFER_ALIGNMENT,
///         at most 65535
/// @tparam OUT_NTB_SIZE: the same for OUT, and a multiple of the OUT endpoint's packet size
/// @tparam NTB_COUNT: NTBs per direction, 2 to @ref stream::bulk::MAX_SLOTS
template <size_t IN_NTB_SIZE, size_t OUT_NTB_SIZE = IN_NTB_SIZE, size_t NTB_COUNT = 2>
struct ntb_buffer
{
    static_assert((NTB_COUNT >= 2) and (NTB_COUNT <= stream::bulk::MAX_SLOTS));
    static_assert((IN_NTB_SIZE % c2usb::USB_TRANSFER_ALIGNMENT) == 0);
    static_assert((OUT_NTB_SIZE % c2usb::USB_TRANSFER_ALIGNMENT) == 0);
    static_assert(usb::cdc::ncm::ntb_layout<16>::buffer_size_valid(IN_NTB_SIZE));
    static_assert(usb::cdc::ncm::ntb_layout<16>::buffer_size_valid(OUT_NTB_SIZE));

    using in_array = std::array<uint32_t, NTB_COUNT * IN_NTB_SIZE / sizeof(uint32_t)>;
    using out_array = std::array<uint32_t, NTB_COUNT * OUT_NTB_SIZE / sizeof(uint32_t)>;

    c2usb::usb_transfer_buffer<in_array> in;
    c2usb::usb_transfer_buffer<out_array> out;
    // raw, as nonzero initializers would place the whole object in the initialized data
    c2usb::usb_transfer_buffer<std::array<std::byte, sizeof(notifications)>> notification;
};

enum struct state : uint8_t
{
    DISABLED = 0,
    ENABLED = 1,
    SUSPENDED = 2,
    CONNECTED = 3,
};

class network_interface : public c2usb::interface
{
  public:
    using c2usb::interface::interface;

    virtual void state_change(function& func, state old_state, state new_state) = 0;
    virtual void data_received(function& func) = 0;
    virtual void tx_buffer_available([[maybe_unused]] function& func) {}

    /// @brief  A transfer couldn't be started. Call @ref function::retry_transfers() a little later
    ///         asynchronously, otherwise the datagrams wait for the next
    ///         @ref function::commit_datagram() or @ref function::peek_datagram() call.
    virtual void transfer_retry_needed([[maybe_unused]] function& func) {}
};

/// @brief  The CDC-NCM function: Ethernet over USB, in NTBs that carry several datagrams.
///
///         The data endpoints are served by bulk streams (see @ref stream::bulk_in and
///         @ref stream::bulk_out), whose slots hold an NTB each. The stream's state tells who owns
///         an NTB, the function only lays them out:
///         - The streams run while the link is connected: they're started once the connection
///           notification is sent, and stopped by the disconnection, and when the host disables
///           the data interface. Stopping drops the datagrams that aren't sent or consumed yet.
///         - A failed transfer isn't retried by the streams. The function retries on resume, and
///           when the host clears an endpoint's halt, otherwise the network interface is asked to,
///           see @ref network_interface::transfer_retry_needed().
///
///         The datagrams are sent by one thread at a time (@ref allocate_datagram(),
///         @ref commit_datagram(), @ref discard_datagram(), @ref send_datagram()), and received by
///         one thread (@ref peek_datagram(), @ref consume_datagram()).
class function : public cdc::function
{
  public:
    /// @brief  The configuration entry, with the data endpoints bound to the function's streams.
    ///         A streamed bulk OUT endpoint describes no NAK rate.
    [[nodiscard]] df::config::elements<5> config_entry(const config::endpoint& out_ep,
                                                       const config::endpoint& in_ep,
                                                       const config::endpoint& notify_in_ep)
    {
        return cdc::function::config_entry(config::endpoint(out_ep.descriptor(), rx_),
                                           config::endpoint(in_ep.descriptor(), tx_), notify_in_ep,
                                           1);
    }

    [[nodiscard]] df::config::elements<5>
    config_entry(usb::speed speed, endpoint::address out_ep_addr, endpoint::address in_ep_addr,
                 endpoint::address notify_in_ep_addr, uint8_t notify_in_ep_interval)
    {
        return config_entry(
            config::endpoint::bulk(out_ep_addr, speed), config::endpoint::bulk(in_ep_addr, speed),
            config::endpoint::interrupt(notify_in_ep_addr, sizeof(usb::cdc::notification::header),
                                        notify_in_ep_interval));
    }

    /// @brief Create a new CDC NCM function instance
    /// @param if_address: the MAC address assigned to the host interface
    /// @param netif: the network interface to use for this function
    /// @param buffers: the memory of the NTBs and the notifications, it must outlive the function
    /// @param name: the name of the function
    template <size_t IN_NTB_SIZE, size_t OUT_NTB_SIZE, size_t NTB_COUNT>
    function(const usb::cdc::mac_address& if_address, network_interface& netif,
             ntb_buffer<IN_NTB_SIZE, OUT_NTB_SIZE, NTB_COUNT>& buffers, const char_t* name = {})
        : function(if_address, netif, *buffers.in, *buffers.out, NTB_COUNT,
                   buffers.notification->data(), name)
    {}

    /// @brief  Connect the link with the specified bitrate
    /// @param  bitrate: the bitrate to use for the connection
    /// @return result of the connection message transmission
    c2usb::result connect(uint32_t bitrate);

    /// @brief  Connect the link with an automatically determined bitrate
    /// @return result of the connection message transmission
    c2usb::result connect();

    /// @brief  Disconnect the link
    /// @return result of the disconnection message transmission
    c2usb::result disconnect();

    /// @brief  The current received datagram, without advancing: repeated calls return the same one
    ///         until @ref consume_datagram(), or until the link is reset, which drops it.
    ///         The returned memory stays valid until the next call of this, even if the link is
    ///         reset meanwhile.
    /// @return a span of the datagram data, or empty if no datagram is available
    std::span<const uint8_t> peek_datagram();

    /// @brief  Advances past the datagram that @ref peek_datagram() returned: its next call returns
    ///         the next one. Without such a datagram it does nothing.
    void consume_datagram() { rx_advance_ = true; }

    /// @brief  Starts the transfers that failed to start or were aborted, if there's something to
    ///         send, or space to receive. Callable from any thread, but not from
    ///         @ref network_interface::transfer_retry_needed().
    void retry_transfers()
    {
        rx_.resume();
        tx_.resume();
    }

    /// @brief  Allocate space for a datagram to be filled in-place, and to be committed with
    ///         commit_datagram(), or released with discard_datagram().
    ///         Until then the NTB being assembled belongs to the caller, so only one datagram
    ///         may be allocated at a time.
    /// @param  size: the size of the datagram to allocate
    /// @param  dg: a span that will be set to the allocated datagram space
    /// @return result indicating success or failure; resource_unavailable_try_again when all
    ///         NTBs are full, then @ref network_interface::tx_buffer_available() signals when
    ///         to retry; not_enough_memory when the datagram doesn't fit in an empty NTB (of the
    ///         size that the host set)
    c2usb::result allocate_datagram(size_t size, std::span<uint8_t>& dg);

    /// @brief  Commit a datagram that was allocated with allocate_datagram() for transmission
    /// @param  dg: the datagram span returned by the last allocate_datagram() call
    /// @param hold: true to wait for more datagrams to send along with this one, if another one
    ///         of its size fits. They're sent when the NTB is full, when a datagram is committed
    ///         without @p hold, or by @ref flush(), which the caller must ensure
    /// @return result indicating transmission success, or failure: connection_reset when the
    ///         link was reset or disconnected since the allocation, the datagram is dropped then
    c2usb::result commit_datagram(const std::span<uint8_t>& dg, bool hold = false);

    /// @brief  Sends the datagrams that are held, from any thread.
    void flush() { tx_.flush(); }
    /// @return true if there are datagrams held, which need a @ref flush()
    [[nodiscard]] bool holding() const { return tx_.holding(); }

    /// @brief  Release a datagram that was allocated with allocate_datagram(), without sending it
    void discard_datagram();

    /// @brief  Send a datagram to the host, allocating space and committing it automatically
    /// @tparam TRange: a range type with value type convertible to uint8_t
    /// @param  range: the range of datagram data to send
    /// @return result indicating transmission success, or failure
    template <typename TRange>
    c2usb::result send_datagram(const TRange& range)
        requires(std::ranges::range<TRange>)
    {
        std::span<uint8_t> dg;
        auto result = allocate_datagram(std::ranges::size(range), dg);
        if (result != c2usb::result::ok)
        {
            return result;
        }
        std::copy(std::ranges::begin(range), std::ranges::end(range), dg.begin());
        return commit_datagram(dg);
    }

    /// @brief  Get the current state of the function
    /// @return the current state
    [[nodiscard]] state get_state() const { return state_.load(std::memory_order_acquire); }

    /// @return true if the data interface was enabled at high speed
    [[nodiscard]] bool high_speed() const
    {
        return in_ep_mps() > 64; // 64 is full speed maximum packet size
    }

    /// @return the network interface the function was created with
    [[nodiscard]] network_interface& get_network_interface() const { return netif_; }

    /// @brief  Clean up the network interface and scrub NTB buffers,
    ///         so the function can be safely destroyed.
    /// @return reference to the network interface to allow freeing it
    network_interface& cleanup()
    {
        tx_.scrub();
        rx_.scrub();
        return netif_;
    }

  private:
    function(const usb::cdc::mac_address& if_address, network_interface& netif,
             const std::span<uint32_t>& in, const std::span<uint32_t>& out,
             stream::bulk::slot_index ntb_count, std::byte* notification_memory, const char_t* name)
        : cdc::function(name, EXTRA_STRING_COUNT),
          if_address_(if_address),
          netif_(netif),
          notifications_(*::new (static_cast<void*>(notification_memory)) notifications),
          tx_{*this, in, ntb_count},
          rx_{*this, out, ntb_count}
    {}

    static constexpr unsigned NTB_SIZE = 16;
    using ntb_layout = usb::cdc::ncm::ntb_layout<NTB_SIZE>;
    // these live in the slots of the streams
    using tx_ntb = usb::cdc::ncm::tx_ntb<NTB_SIZE>;
    using rx_ntb = usb::cdc::ncm::rx_ntb<NTB_SIZE>;

    /// @brief  The IN stream: assembles an NTB in each slot.
    class tx_stream final : public stream::bulk_in
    {
      public:
        using limits = usb::cdc::ncm::ntb_input_limits<NTB_SIZE>;

        tx_stream(function& owner, const std::span<uint32_t>& buffer, slot_index ntb_count)
            : stream::bulk_in(as_bytes(buffer), ntb_count, true),
              owner_(owner),
              limits_(default_limits())
        {}

        /// @brief  The limits that the host set. They're set in the device context, at any time:
        ///         - An NTB keeps the limits that it was started with, unless it's still empty when
        ///           the next datagram is allocated. So an NTB that holds a datagram, is sealed, or
        ///           is in flight when the limits change is sent as it is.
        ///         - Whether a ZLP ends a transfer is decided by the size limit at its completion.
        [[nodiscard]] limits get_limits() const { return limits_.load(); }
        void set_limits(const limits& value) { limits_.store(value); }
        [[nodiscard]] limits default_limits() const { return {.max_size = slot_size()}; }
        /// @brief  Starts the sequence numbers over, while the stream is stopped.
        void restart_sequence() { sequence_.store(0); }
        [[nodiscard]] bool holding() const { return load().has(HELD); }
        /// @return true if the NTB has space for another datagram like the one being written
        [[nodiscard]] bool fits_another(const std::span<uint8_t>& dg) const
        {
            if (dg.size() > (slot_size() / 2U))
            {
                return false;
            }
            const auto slot = find(load(), APP);
            return (slot != NO_SLOT) and tx_ntb::in(slot_space(slot)).fits_two(dg.size());
        }

      private:
        void format_init(slot_index slot, const std::span<uint8_t>& space) override;
        std::span<uint8_t> format_allocate(slot_index slot, const std::span<uint8_t>& space,
                                           size_t size) override;
        void format_commit(slot_index slot, const std::span<uint8_t>& space,
                           const std::span<uint8_t>& written) override;
        size_type format_seal(slot_index slot, const std::span<uint8_t>& space) override;
        [[nodiscard]] size_t zlp_limit() const override { return get_limits().max_size; }
        void on_space() override { owner_.netif_.tx_buffer_available(owner_); }
        void on_retry_needed() override { owner_.netif_.transfer_retry_needed(owner_); }

        function& owner_;
        std::atomic<limits> limits_;
        static_assert(sizeof(std::atomic<limits>) <= sizeof(uintptr_t)); // load/store only
        std::atomic<uint16_t> sequence_;
    };

    /// @brief  The OUT stream: receives an NTB (or several concatenated ones) in each slot.
    class rx_stream final : public stream::bulk_out
    {
      public:
        rx_stream(function& owner, const std::span<uint32_t>& buffer, slot_index ntb_count)
            : stream::bulk_out(as_bytes(buffer), ntb_count), owner_(owner)
        {}
        /// @brief  The same as @ref front(), writable: the held slot is the consumer's.
        [[nodiscard]] std::span<uint8_t> front_space()
        {
            const auto received = front();
            if (received.empty())
            {
                return {};
            }
            return {slot_data(front_slot()), received.size()};
        }

      private:
        void on_data() override { owner_.netif_.data_received(owner_); }
        void on_retry_needed() override { owner_.netif_.transfer_retry_needed(owner_); }

        function& owner_;
    };

    [[nodiscard]] static std::span<uint8_t> as_bytes(const std::span<uint32_t>& buffer)
    {
        return {std_layout_cast<uint8_t*>(buffer.data()), buffer.size_bytes()};
    }

    void describe_config(const config::interface& iface, uint8_t if_index,
                         df::buffer& buffer) const override;
    void send_string(uint8_t rel_index, string_message& smsg) override;
    void control_request(message& msg, const config::interface& iface) override;
    void enable(const config::interface& iface, uint8_t alt_sel) override;
    void disable(const config::interface& iface) override;
    void power_state_change(usb::power::state power_state, bool remote_wake) override;
    void handle_control_request(message& msg, ep_handle eph) override;
    c2usb::result begin_link_change(state from);
    c2usb::result send_notifications(size_t size);
    void notify_ep_callback(const transfer& xfer);
    void ep_callback(const transfer& xfer) override
    {
        // the data endpoints' transfers go to their streams
        if (xfer.endpoint() == ep_notify_handle())
        {
            notify_ep_callback(xfer);
        }
    }
    [[nodiscard]] uint8_t get_alt_setting(const config::interface& iface) const override;
    void get_msos2_subset(const config::interface& iface, uint8_t iface_index,
                          df::buffer& buffer) const override;

    static constexpr unsigned EXTRA_STRING_COUNT = 1; // MAC address as string descriptor

    const usb::cdc::mac_address& if_address_;
    network_interface& netif_;
    notifications& notifications_; // the application's memory
    std::atomic<state> state_;
    // a notification transfer is in progress
    std::atomic<bool> notifying_;

    // the consumer's position, only accessed by the consumer: a reset reaches it through the
    // stream, which then returns another NTB, or none
    bool rx_advance_{}; // the current datagram is consumed
    rx_ntb* rx_ntb_{};  // the NTB of the current datagram, in the slot that the consumer holds

    tx_stream tx_;
    rx_stream rx_;
};

constexpr usb::class_info class_info()
{
    return {usb::cdc::CLASS_CODE, usb::cdc::subclass::NETWORK_CONTROL_MODEL,
            usb::cdc::protocol_code::USB};
}
constexpr usb::class_info data_class_info()
{
    return {usb::cdc::data::CLASS_CODE, usb::cdc::data::SUBCLASS_CODE,
            usb::cdc::data::protocol_code::NCM_NTB};
}

} // namespace usb::df::cdc::ncm

#pragma pop_macro("USB")
