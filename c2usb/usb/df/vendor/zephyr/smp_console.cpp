// SPDX-License-Identifier: MPL-2.0
#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <tuple>
#include "c2usb.hpp"
#include "usb/df/class/cdc_acm.hpp"
#include "usb/df/vendor/zephyr/smp_console.hpp"
#include <mgmt/mcumgr/transport/smp_internal.h>
#include <zephyr/autoconf.h>
#include <zephyr/drivers/usb/usb_buf.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>

LOG_MODULE_REGISTER(smp_console, CONFIG_C2USB_MCUMGR_SMP_CONSOLE_LOG_LEVEL);

namespace usb::df::zephyr
{
smp_console& smp_console::handle()
{
    // the buffers and their slots have to be USB transfer aligned
    static_assert(((CONFIG_C2USB_MCUMGR_SMP_CONSOLE_TX_BUFFER_SIZE / 2) %
                   c2usb::USB_TRANSFER_ALIGNMENT) == 0);
    static_assert(
        (CONFIG_C2USB_MCUMGR_SMP_CONSOLE_RX_BUFFER_SIZE % c2usb::USB_TRANSFER_ALIGNMENT) == 0);
    // placed and aligned as the UDC driver needs it
    static_assert((UDC_BUF_ALIGN % c2usb::USB_TRANSFER_ALIGNMENT) == 0);
    UDC_STATIC_BUF_DEFINE(tx, CONFIG_C2USB_MCUMGR_SMP_CONSOLE_TX_BUFFER_SIZE);
    UDC_STATIC_BUF_DEFINE(rx, CONFIG_C2USB_MCUMGR_SMP_CONSOLE_RX_BUFFER_SIZE);
    static smp_console transport(tx, rx);
    return transport;
}

smp_console::smp_console(const std::span<uint8_t>& tx_buffer, const std::span<uint8_t>& rx_buffer)
    : function(CONFIG_C2USB_MCUMGR_SMP_CONSOLE_FUNCTION_NAME[0]
                   ? CONFIG_C2USB_MCUMGR_SMP_CONSOLE_FUNCTION_NAME
                   : nullptr,
               rx_, tx_),
      tx_{*this, tx_buffer},
      rx_{*this, rx_buffer}
{
    smp_.functions.output = smp_tx_packet;
    // still called by older Zephyr versions
    // NOLINTNEXTLINE(clang-diagnostic-deprecated-declarations)
    smp_.functions.get_mtu = smp_get_mtu;
    [[maybe_unused]] int ret = ::smp_transport_init(&smp_);
    assert(ret == 0);
#ifdef CONFIG_SMP_CLIENT
    smp_client_transport_.smpt = &smp_;
    smp_client_transport_.smpt_type = SMP_SERIAL_TRANSPORT;
    ::smp_client_transport_register(&smp_client_transport_);
#endif
}

smp_console::~smp_console()
{
    retry_work_.cancel();
    reset_rx();
}

void smp_console::schedule_retry()
{
    // a retry that is scheduled already isn't postponed
    std::ignore = retry_work_.schedule(std::chrono::milliseconds(5));
}

void smp_console::retry_work_handler([[maybe_unused]] ::zephyr::work_delayable* work)
{
    assert(work == &handle().retry_work_);
    handle().resume();
}

void smp_console::set_line(const line_config& old_cfg, const line_config& new_cfg)
{
    if (old_cfg.data_terminal_ready() != new_cfg.data_terminal_ready())
    {
        set_active(new_cfg.data_terminal_ready());
    }
}

void smp_console::reset_line()
{
    set_active(false);
}

void smp_console::set_active(bool active)
{
    LOG_DBG("active? %d", active);
    active_.store(active);
    // data of the previous session isn't sent
    tx_.discard();
    reset_rx();
    if (active)
    {
        resume();
    }
    else
    {
        // unblock the SMP thread waiting for TX space, its writes fail from now on
        tx_signal_.release();
    }
}

smp_console::rx_stream::size_type
smp_console::rx_stream::on_received([[maybe_unused]] slot_index slot,
                                    const std::span<uint8_t>& data)
{
    if (owner_.get_line_config().data_terminal_ready())
    {
        // process each line delimited by '\n'
        for (size_t offset = 0; offset < data.size();)
        {
            auto remaining = data.subspan(offset);
            auto newline = std::ranges::find(remaining, '\n');
            size_t length = newline == remaining.end()
                                ? remaining.size()
                                : static_cast<size_t>(newline - remaining.begin()) + 1;

            owner_.process_rx_range(remaining.first(length));
            offset += length;
        }
    }
    // nothing to publish
    return 0;
}

void smp_console::process_rx_range(const std::span<uint8_t>& rx)
{
    bool delimited = rx.back() == '\n';

    // oversized fragment, discard it
    if ((rx.size() + smp_rx_fragment_size_) > smp_rx_fragment_.size())
    {
        smp_rx_fragment_size_ = smp_rx_fragment_.size();
        if (delimited)
        {
            reset_rx();
        }
        return;
    }

    // append the received fragment to the buffer
    std::ranges::copy(rx, smp_rx_fragment_.begin() + smp_rx_fragment_size_);
    smp_rx_fragment_size_ += rx.size();

    if (delimited)
    {
        // process the complete fragment
        if (auto* packet = ::mcumgr_serial_process_frag(&smp_rx_ctxt_, smp_rx_fragment_.data(),
                                                        static_cast<int>(smp_rx_fragment_size_));
            packet != nullptr)
        {
            ::smp_rx_req(&smp_, packet);
        }
        smp_rx_fragment_size_ = 0;
    }
}

void smp_console::reset_rx()
{
    smp_rx_fragment_size_ = 0;
    if (smp_rx_ctxt_.nb != nullptr)
    {
        smp_packet_free(smp_rx_ctxt_.nb);
        smp_rx_ctxt_.nb = nullptr;
    }
    smp_rx_ctxt_.pkt_len = 0;
}

int smp_console::smp_tx_raw(const void* data, int len)
{
    auto* self = &handle();
    assert(len > 0);
    const auto* bytes = static_cast<const uint8_t*>(data);
    auto rest = static_cast<size_t>(len);
    while (rest > 0)
    {
        if (not self->active_.load())
        {
            return -ENOTCONN;
        }
        if (auto count = self->tx_.write({bytes, rest}); count > 0)
        {
            bytes += count;
            rest -= count;
        }
        else if (not self->tx_.running())
        {
            // the data interface is down
            return -ENOTCONN;
        }
        else
        {
            self->tx_signal_.acquire();
        }
    }
    return 0;
}

int smp_console::smp_tx_packet(::net_buf* buf)
{
    int ret = -ENOTCONN;

    if (auto* self = &handle(); self->active_.load())
    {
        std::ignore = self->tx_signal_.try_acquire();
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): Zephyr net_buf API
        ret = mcumgr_serial_tx_pkt(buf->data, buf->len, smp_tx_raw);
    }

    smp_packet_free(buf);
    return ret;
}

uint16_t smp_console::smp_get_mtu([[maybe_unused]] const ::net_buf* buf)
{
    return CONFIG_C2USB_MCUMGR_SMP_CONSOLE_MTU;
}

} // namespace usb::df::zephyr
