// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <atomic>
#include <optional>
#include "usb/df/class/cdc_acm.hpp"
#include "usb/df/stream/bulk.hpp"
#include "usb/df/stream/bulk_out.hpp"
#include "usb/df/stream/byte_in.hpp"
#include <zephyr/shell/shell.h>
#include <zephyr/work_queue.hpp>
#if CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT
#include <zephyr/mgmt/mcumgr/transport/serial.h>
#include <zephyr/mgmt/mcumgr/transport/smp.h>
#endif

namespace usb::df::zephyr
{
// NOLINTNEXTLINE(cppcoreguidelines-virtual-class-destructor): singleton, see handle()
class shell : public usb::df::cdc::acm::function
{
  public:
#if CONFIG_C2USB_SHELL_BACKEND
    static shell& handle();
#endif

  private:
    using slot_index = stream::bulk::slot_index;
    static constexpr slot_index SLOTS = 2;
    class tx_stream final : public stream::byte_in
    {
      public:
        tx_stream(shell& owner, const std::span<uint8_t>& buffer)
            : stream::byte_in(buffer, SLOTS), owner_(owner)
        {}

      private:
        void on_space() override { owner_.tx_done_handler(); }
        void on_retry_needed() override { owner_.schedule_retry(); }

        shell& owner_;
    };
    class rx_stream final : public stream::bulk_out
    {
      public:
        rx_stream(shell& owner, const std::span<uint8_t>& buffer)
            : stream::bulk_out(buffer, SLOTS), owner_(owner)
        {}

      private:
#if CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT
        // takes the SMP frames out of the data, the shell reads the rest
        size_type on_received(slot_index slot, const std::span<uint8_t>& data) override;
#endif
        void on_data() override { owner_.rx_ready_handler(); }
        void on_retry_needed() override { owner_.schedule_retry(); }

        shell& owner_;
    };

    shell(const std::span<uint8_t>& tx_buffer, const std::span<uint8_t>& rx_buffer);
    ~shell();

    void set_line(const line_config& old_cfg, const line_config& new_cfg) override;
    void reset_line() override;

    static int shell_tp_init(const ::shell_transport* transport, const void* config,
                             ::shell_transport_handler_t evt_handler, void* context);
    static int shell_tp_uninit(const ::shell_transport* transport);
    static int shell_tp_enable(const ::shell_transport* transport, bool blocking_tx);
    static int shell_tp_write(const ::shell_transport* transport, const void* data, size_t length,
                              size_t* cnt);
    static int shell_tp_read(const ::shell_transport* transport, void* data, size_t length,
                             size_t* cnt);
    void change_active(bool active);
    static const ::shell_transport_api& shell_tp_api();

    void tp_handler(::shell_transport_evt evt)
    {
        if (tp_handler_)
        {
            tp_handler_(evt, shell_context_);
        }
    }
    void tx_done_handler() { tp_handler(::shell_transport_evt::SHELL_TRANSPORT_EVT_TX_RDY); }
    void rx_ready_handler() { tp_handler(::shell_transport_evt::SHELL_TRANSPORT_EVT_RX_RDY); }

    static void state_work_handler(::zephyr::work_delayable* work);
    void state_work();
    void schedule_retry();

    ::shell_transport_handler_t tp_handler_{};
    void* shell_context_{};
    ::zephyr::work_delayable state_work_{&shell::state_work_handler};
    std::atomic<bool> active_;
    tx_stream tx_;
    rx_stream rx_;
#if CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT
    // Per slot, a byte to read before its data, 0 if none: the end of the previous slot, held back
    // as a possible SMP frame start.
    std::array<uint8_t, SLOTS> restored_bytes_{};
    ::smp_transport smp_{};
    ::mcumgr_serial_rx_ctxt smp_rx_ctxt_{};
    std::array<uint8_t, MCUMGR_SERIAL_MAX_FRAME> smp_rx_fragment_{};
    size_t smp_rx_fragment_size_{};

    static int smp_tx_packet(::net_buf* buf);
    static uint16_t smp_get_mtu(const ::net_buf* buf);
    static int smp_tx_raw(const void* data, int len);
    std::optional<uint8_t> consume_smp_data(std::span<uint8_t>& rx);
#endif // CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT
};

} // namespace usb::df::zephyr
