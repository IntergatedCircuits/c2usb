// SPDX-License-Identifier: MPL-2.0
#include "usb/df/vendor/zephyr/shell.hpp"
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <tuple>
#include "c2usb.hpp"
#include "usb/df/class/cdc_acm.hpp"
#include <zephyr/drivers/usb/usb_buf.h>
#if CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT
#include <optional>
#include <mgmt/mcumgr/transport/smp_internal.h>
#include <zephyr/net_buf.h>
#endif

extern "C" const struct shell* c2usb_shell_handle();
// defined by the Zephyr shell macros
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
extern struct shell_transport c2usb_shell_transport;

namespace usb::df::zephyr
{

shell& shell::handle()
{
    // the buffers and their slots have to be USB transfer aligned
    static_assert(
        ((CONFIG_C2USB_SHELL_BACKEND_TX_BUFFER_SIZE / SLOTS) % c2usb::USB_TRANSFER_ALIGNMENT) == 0);
    static_assert(
        ((CONFIG_C2USB_SHELL_BACKEND_RX_BUFFER_SIZE / SLOTS) % c2usb::USB_TRANSFER_ALIGNMENT) == 0);
    // placed and aligned as the UDC driver needs it
    static_assert((UDC_BUF_ALIGN % c2usb::USB_TRANSFER_ALIGNMENT) == 0);
    UDC_STATIC_BUF_DEFINE(tx, CONFIG_C2USB_SHELL_BACKEND_TX_BUFFER_SIZE);
    UDC_STATIC_BUF_DEFINE(rx, CONFIG_C2USB_SHELL_BACKEND_RX_BUFFER_SIZE);
    static shell sh(tx, rx);
    return sh;
}

inline const ::shell_transport_api& shell::shell_tp_api()
{
    static const ::shell_transport_api api = {
        .init = shell_tp_init,
        .uninit = shell_tp_uninit,
        .enable = shell_tp_enable,
        .write = shell_tp_write,
        .read = shell_tp_read,
    };
    return api;
}

void shell::change_active(bool active)
{
    // called from the USB dispatch context, which must not block on the shell lock
    active_.store(active);
    if (not active)
    {
        // unblock a shell thread waiting for TX space, its writes are dropped from now on
        tx_done_handler();
    }
    state_work_.reschedule(std::chrono::seconds(0));
}

void shell::state_work_handler([[maybe_unused]] ::zephyr::work_delayable* work)
{
    assert(work == &handle().state_work_);
    handle().state_work();
}

void shell::state_work()
{
    constexpr auto retry_delay = std::chrono::milliseconds(10);
    const auto* sh = c2usb_shell_handle();
    int ret = 0;

    if (active_.load())
    {
        if (not ::shell_ready(sh))
        {
            ret = ::shell_start(sh);
        }
    }
    else if (::shell_ready(sh))
    {
        // shell_stop() takes the lock itself on newer Zephyr versions,
        // so the buffers are discarded in a separate critical section
        if (::k_sem_take(&sh->ctx->lock_sem, ::zephyr::to_timeout(retry_delay)) != 0)
        {
            ret = -EBUSY;
        }
        else
        {
            if (not active_.load())
            {
                tx_.discard();
                rx_.discard();
            }
            ::k_sem_give(&sh->ctx->lock_sem);
            ret = ::shell_stop(sh);
        }
    }
    if (ret == -EBUSY)
    {
        state_work_.reschedule(retry_delay);
    }
    resume();
}

void shell::schedule_retry()
{
    // resumes the streams in state_work(), work that is scheduled already isn't postponed
    std::ignore = state_work_.schedule(std::chrono::milliseconds(5));
}

void shell::set_line(const line_config& old_cfg, const line_config& new_cfg)
{
    if (old_cfg.data_terminal_ready() != new_cfg.data_terminal_ready())
    {
        change_active(new_cfg.data_terminal_ready());
    }
}

void shell::reset_line()
{
    change_active(false);
}

shell::shell(const std::span<uint8_t>& tx_buffer, const std::span<uint8_t>& rx_buffer)
    : function(sizeof(CONFIG_SHELL_C2USB_FUNCTION_NAME) > sizeof("")
                   ? CONFIG_SHELL_C2USB_FUNCTION_NAME
                   : nullptr,
               rx_, tx_),
      tx_{*this, tx_buffer},
      rx_{*this, rx_buffer}
{
    assert(c2usb_shell_transport.ctx == nullptr);
    c2usb_shell_transport.ctx = this;
    c2usb_shell_transport.api = &shell::shell_tp_api();

    // CONFIG_SHELL_LOG_BACKEND
    bool log_backend = CONFIG_C2USB_SHELL_BACKEND_LOG_LEVEL > 0;
    uint32_t level = (CONFIG_C2USB_SHELL_BACKEND_LOG_LEVEL > LOG_LEVEL_DBG)
                         ? CONFIG_LOG_MAX_LEVEL
                         : CONFIG_C2USB_SHELL_BACKEND_LOG_LEVEL;

    const struct ::shell_backend_config_flags cfg_flags = SHELL_DEFAULT_BACKEND_CONFIG_FLAGS;
    ::shell_init(c2usb_shell_handle(), this, cfg_flags, log_backend, level);

#if CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT
    smp_.functions.output = &smp_tx_packet;
    // still called by older Zephyr versions
    // NOLINTNEXTLINE(clang-diagnostic-deprecated-declarations)
    smp_.functions.get_mtu = &smp_get_mtu;

    [[maybe_unused]] auto ret = smp_transport_init(&smp_);
#endif
}

shell::~shell()
{
    state_work_.cancel();
    ::shell_uninit(c2usb_shell_handle(), nullptr);
}

int shell::shell_tp_init([[maybe_unused]] const ::shell_transport* transport, const void* config,
                         ::shell_transport_handler_t evt_handler, void* context)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): the config is the shell instance
    auto* self = static_cast<shell*>(const_cast<void*>(config));
    self->tp_handler_ = evt_handler;
    self->shell_context_ = context;
    return 0;
}

int shell::shell_tp_uninit([[maybe_unused]] const ::shell_transport* transport)
{
    return 0;
}

int shell::shell_tp_enable([[maybe_unused]] const ::shell_transport* transport, bool blocking_tx)
{
    // shell thread start: false
    // shell log backend enable, with CONFIG_LOG_MODE_IMMEDIATE=y: true
    // log panic, with CONFIG_LOG_MODE_IMMEDIATE=n: true
    if (blocking_tx)
    {
        // there are two other threads involved in USB data transfer
        return -ENOTSUP;
    }
    return 0;
}

int shell::shell_tp_write(const ::shell_transport* transport, const void* data, size_t length,
                          size_t* cnt)
{
    auto* self = static_cast<shell*>(transport->ctx);
    assert(length);
    *cnt = length;

    if (not self->active_.load())
    {
        // drop data while the pipe is not ready
        self->tx_done_handler();
        return 0;
    }
    *cnt = self->tx_.write({static_cast<const uint8_t*>(data), length});
    if ((*cnt == 0) and not self->tx_.running())
    {
        // the data interface is down: drop the data, as when the pipe is not ready
        *cnt = length;
        self->tx_done_handler();
    }
    return 0;
}

int shell::shell_tp_read(const struct shell_transport* transport, void* data, size_t length,
                         size_t* cnt)
{
    auto* self = static_cast<shell*>(transport->ctx);
    auto* bytes = static_cast<uint8_t*>(data);
#ifdef CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT
    // a byte restored by the SMP demultiplexer goes before its slot's data
    if (not self->rx_.front().empty() and (length > 0))
    {
        if (auto& restored_byte = self->restored_bytes_[self->rx_.front_slot()]; restored_byte != 0)
        {
            *bytes = restored_byte;
            restored_byte = 0;
            *cnt = 1;
            return 0;
        }
    }
#endif
    *cnt = self->rx_.read({bytes, length});
    return 0;
}

#if CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT
shell::rx_stream::size_type shell::rx_stream::on_received(slot_index slot,
                                                          const std::span<uint8_t>& data)
{
    // in place: the shell's data is moved to the slot's start
    auto shell_data = data;
    owner_.restored_bytes_[slot] = owner_.consume_smp_data(shell_data).value_or(0);
    return static_cast<size_type>(shell_data.size());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): byte stream demultiplexer
std::optional<uint8_t> shell::consume_smp_data(std::span<uint8_t>& rx)
{
    std::optional<uint8_t> restored_byte{};
    size_t shell_size{};
    for (size_t pos = 0; pos < rx.size(); ++pos)
    {
        const uint8_t byte = rx[pos];
        switch (smp_rx_fragment_size_)
        {
        case 0:
            // looking for first SMP header byte
            if ((byte == MCUMGR_SERIAL_HDR_PKT_1) or (byte == MCUMGR_SERIAL_HDR_FRAG_1))
                [[unlikely]]
            {
                smp_rx_fragment_[0] = byte;
                smp_rx_fragment_size_ = 1;
            }
            else
            {
                rx[shell_size++] = byte;
            }
            break;

        case 1:
            // use first two bytes to check for header
            smp_rx_fragment_[1] = byte;
            if (auto header = *std_layout_cast<be_uint16_t*>(smp_rx_fragment_.data());
                (header == MCUMGR_SERIAL_HDR_PKT) or (header == MCUMGR_SERIAL_HDR_FRAG))
            {
                smp_rx_fragment_size_ = 2;
            }
            else
            {
                if (pos == 0)
                {
                    // if the first header byte is from the previous RX transfer,
                    // it has to be restored out of buffer
                    restored_byte = smp_rx_fragment_[0];
                }
                else
                {
                    rx[shell_size++] = smp_rx_fragment_[0];
                }
                rx[shell_size++] = byte;
                smp_rx_fragment_size_ = 0;
            }
            break;

        case MCUMGR_SERIAL_MAX_FRAME:
            // oversized fragment, discard until newline
            if (byte == '\n')
            {
                if (smp_rx_ctxt_.nb != nullptr)
                {
                    smp_packet_free(smp_rx_ctxt_.nb);
                    smp_rx_ctxt_.nb = nullptr;
                }
                smp_rx_ctxt_.pkt_len = 0;
                smp_rx_fragment_size_ = 0;
            }
            break;

        default:
            // fragment in progress, continue accumulating
            smp_rx_fragment_[smp_rx_fragment_size_++] = byte;
            if (byte == '\n')
            {
                // payload delimiter, process the fragment and reset state
                auto* nb = mcumgr_serial_process_frag(&smp_rx_ctxt_, smp_rx_fragment_.data(),
                                                      static_cast<int>(smp_rx_fragment_size_));
                if (nb != nullptr)
                {
                    smp_rx_req(&smp_, nb);
                }
                smp_rx_fragment_size_ = 0;
            }
            break;
        }
    }

    rx = rx.first(shell_size);
    return restored_byte;
}

uint16_t shell::smp_get_mtu([[maybe_unused]] const ::net_buf* buf)
{
    return CONFIG_C2USB_SHELL_MCUMGR_TRANSPORT_MTU;
}

int shell::smp_tx_packet(::net_buf* buf)
{
    const auto* sh = c2usb_shell_handle();
    ::k_sem_take(&sh->ctx->lock_sem, K_FOREVER);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): Zephyr net_buf API
    int ret = mcumgr_serial_tx_pkt(buf->data, buf->len, &smp_tx_raw);
    ::k_sem_give(&sh->ctx->lock_sem);
    smp_packet_free(buf);
    return ret;
}

int shell::smp_tx_raw(const void* data, int len)
{
    const auto* sh = c2usb_shell_handle();
    if (len < 0)
    {
        return -EINVAL;
    }

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t offset{};
    const auto length = static_cast<size_t>(len);
    while (offset < length)
    {
        size_t count{};
        int err = shell_tp_write(&::c2usb_shell_transport, bytes + offset, length - offset, &count);
        if (err != 0)
        {
            return err;
        }
        if (count > length - offset)
        {
            return -EIO;
        }
        if (count == 0)
        {
            ::k_event_wait(&sh->ctx->signal_event, SHELL_SIGNAL_TXDONE, false, K_FOREVER);
            ::k_event_clear(&sh->ctx->signal_event, SHELL_SIGNAL_TXDONE);
        }
        else
        {
            offset += count;
        }
    }
    return 0;
}
#endif

} // namespace usb::df::zephyr
