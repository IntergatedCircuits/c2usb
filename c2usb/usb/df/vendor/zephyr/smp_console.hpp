// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include "usb/df/class/cdc_acm.hpp"
#include "usb/df/stream/bulk_out.hpp"
#include "usb/df/stream/byte_in.hpp"
#include <zephyr/mgmt/mcumgr/transport/serial.h>
#include <zephyr/mgmt/mcumgr/transport/smp.h>
#include <zephyr/semaphore.hpp>
#include <zephyr/work_queue.hpp>

namespace usb::df::zephyr
{
// NOLINTNEXTLINE(cppcoreguidelines-virtual-class-destructor): singleton, see handle()
class smp_console : public usb::df::cdc::acm::function
{
  public:
#if CONFIG_C2USB_MCUMGR_SMP_CONSOLE
    static smp_console& handle();
#endif

  private:
    class tx_stream final : public stream::byte_in
    {
      public:
        tx_stream(smp_console& owner, const std::span<uint8_t>& buffer)
            : stream::byte_in(buffer, 2), owner_(owner)
        {}

      private:
        void on_space() override { owner_.tx_signal_.release(); }
        void on_retry_needed() override { owner_.schedule_retry(); }

        smp_console& owner_;
    };
    /// @brief  One slot is enough, as the data is processed in the completion context.
    class rx_stream final : public stream::bulk_out
    {
      public:
        rx_stream(smp_console& owner, const std::span<uint8_t>& buffer)
            : stream::bulk_out(buffer, 1), owner_(owner)
        {}

      private:
        size_type on_received(slot_index slot, const std::span<uint8_t>& data) override;
        void on_retry_needed() override { owner_.schedule_retry(); }

        smp_console& owner_;
    };

    smp_console(const std::span<uint8_t>& tx_buffer, const std::span<uint8_t>& rx_buffer);
    ~smp_console();

    void set_line(const line_config& old_cfg, const line_config& new_cfg) override;
    void reset_line() override;
    void set_active(bool active);
    void process_rx_range(const std::span<uint8_t>& rx);
    void reset_rx();

    static int smp_tx_packet(::net_buf* buf);
    static uint16_t smp_get_mtu(const ::net_buf* buf);
    static int smp_tx_raw(const void* data, int len);
    void schedule_retry();
    static void retry_work_handler(::zephyr::work_delayable* work);

    tx_stream tx_;
    rx_stream rx_;
    ::smp_transport smp_{};
    ::mcumgr_serial_rx_ctxt smp_rx_ctxt_{};
#ifdef CONFIG_SMP_CLIENT
    ::smp_client_transport_entry smp_client_transport_{};
#endif
    std::array<uint8_t, MCUMGR_SERIAL_MAX_FRAME> smp_rx_fragment_{};
    size_t smp_rx_fragment_size_{};
    ::zephyr::binary_semaphore tx_signal_{0};
    ::zephyr::work_delayable retry_work_{&smp_console::retry_work_handler};
    std::atomic<bool> active_;
};

} // namespace usb::df::zephyr
