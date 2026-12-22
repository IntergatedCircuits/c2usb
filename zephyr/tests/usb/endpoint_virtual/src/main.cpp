// Tests that every transfer of an endpoint completes exactly once: a cancelled or closed transfer
// reports its cancellation, and never completes a later transfer.
// A second function in the configuration has streamed endpoints (served by a test-only
// stream::base), next to a plain one, to test how the MAC routes the streams' calls.
// The test function performs the endpoint operations in the c2usb thread, when the host sends
// it a vendor request. As the SETUP packets are processed in order with the endpoint transfers,
// the reply to the request also tells that the transfers before it are processed.
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/ztest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include <span>
#include <initializer_list>
#include <string_view>

#include <usb/df/config_factory.hpp>
#include <usb/df/device.hpp>
#include <usb/df/function.hpp>
#include <usb/df/message.hpp>
#include <usb/df/stream/base.hpp>
#include <usb/df/vendor/zephyr/udc_mac.hpp>
#include <usb/product_info.hpp>
#include <usb/standard/descriptors.hpp>
#include <usb_host.hpp>
#include <zephyr/semaphore.hpp>
#include <zephyr/thread.hpp>

LOG_MODULE_REGISTER(c2usb_usb_endpoint_virtual, LOG_LEVEL_DBG);

using namespace zephyr;
using namespace std::chrono_literals;

namespace
{
constexpr usb::product_info PRODUCT_INFO{0x2fe3, "C2USB", 0x1203, "C2USB Endpoint Test",
                                         usb::version("1.0")};
constexpr usb::endpoint::address BULK_OUT{0x01};
constexpr usb::endpoint::address BULK_IN{0x81};

/// @brief The endpoint operations that the host can request.
enum class op : uint8_t
{
    NONE,
    SEND,        // send the current text on the IN endpoint
    RECEIVE,     // receive on the OUT endpoint
    CANCEL_IN,   // cancel the IN transfer
    CANCEL_OUT,  // cancel the OUT transfer
    STALL_IN,    // halt the IN endpoint
    STALL_OUT,   // halt the OUT endpoint
    UNSTALL_IN,  // clear the IN endpoint halt
    UNSTALL_OUT, // clear the OUT endpoint halt
};
constexpr size_t MAX_OPS = 4;
using op_results = std::array<int16_t, MAX_OPS>;
constexpr uint8_t VENDOR_RUN_OPS = 1;
// control OUT data copied into a target that isn't a whole number of packets
constexpr uint8_t VENDOR_WRITE_TARGET = 2;
// reads back the target of VENDOR_WRITE_TARGET, with the guard bytes after it
constexpr uint8_t VENDOR_READ_TARGET = 3;
constexpr size_t TARGET_SIZE = 5;
constexpr uint8_t TARGET_GUARD = 0xa5;
using target_area = std::array<uint8_t, 16>;
// control OUT data copied into a large target outside the control buffer, wValue is the size
constexpr uint8_t VENDOR_WRITE_LARGE = 4;
// reads back the sum of the large target's received bytes, and whether its guard is intact
constexpr uint8_t VENDOR_READ_LARGE = 5;
constexpr size_t LARGE_MAX = 1024;
struct large_result
{
    uint32_t sum;
    uint32_t guard_ok;
};
// a control read (wLength > 0) answered with no data
constexpr uint8_t VENDOR_READ_EMPTY = 6;
// accepted in any direction, with the function registered for its completion
constexpr uint8_t VENDOR_NOTIFY = 7;
// reads back the completions of VENDOR_NOTIFY, and clears them
constexpr uint8_t VENDOR_READ_COMPLETIONS = 8;
struct completion_counts
{
    uint16_t completed;
    uint16_t aborted;
    uint16_t other_request; // completions of a request that isn't VENDOR_NOTIFY
};

constexpr int16_t NOT_ATTEMPTED = 1;
const int16_t CONNECTION_RESET = int16_t(usb::result(usb::result::connection_reset).to_int());
const int16_t CANCELLED = int16_t(usb::result(std::errc::operation_canceled).to_int());

struct completion
{
    bool in{};
    bool valid_handle{};
    bool in_caller_thread{};
    int16_t result{};
    int16_t resubmit{NOT_ATTEMPTED};
    uint16_t size{};
    std::array<uint8_t, 16> data{};

    [[nodiscard]] std::string_view text() const
    {
        return {reinterpret_cast<const char*>(data.data()), std::min<size_t>(size, data.size())};
    }
};

K_MSGQ_DEFINE(completions, sizeof(completion), 8, alignof(completion));

/// @brief Vendor function with one bulk OUT and one bulk IN endpoint, which records every
///        transfer completion that the MAC reports.
class endpoint_test_function : public usb::df::named_function
{
  public:
    endpoint_test_function()
        : named_function("ep-test")
    {}

    [[nodiscard]] usb::df::config::elements<3> config_entry(const usb::df::config::endpoint& out_ep,
                                                            const usb::df::config::endpoint& in_ep)
    {
        return usb::df::config::to_elements({usb::df::config::interface{*this}, out_ep, in_ep});
    }
    [[nodiscard]] usb::df::config::elements<3> config_entry(usb::speed speed)
    {
        return config_entry(usb::df::config::endpoint::bulk(BULK_OUT, speed),
                            usb::df::config::endpoint::bulk(BULK_IN, speed));
    }

    // the following settings are made by the test thread, while the c2usb thread is idle

    /// @brief The text that SEND transmits.
    void set_text(std::string_view text)
    {
        tx_len_ = std::min(text.size(), tx_.size());
        std::memcpy(tx_.data(), text.data(), tx_len_);
    }
    /// @brief When set, the cancellation callbacks start a new transfer on their endpoint.
    void set_resubmit_on_cancel(bool resubmit) { resubmit_on_cancel_ = resubmit; }
    /// @brief When set, the cancellation callbacks close their endpoint (again).
    void set_close_on_cancel(bool close) { close_on_cancel_ = close; }
    /// @brief The next successful IN completion blocks the c2usb thread, until @ref unblock()
    ///        runs the operations in it.
    void block_next_in_completion() { block_in_ = true; }
    bool wait_blocked() { return blocked_.try_acquire_for(1s); }
    op_results unblock(std::initializer_list<op> ops)
    {
        std::ranges::copy(ops, unblock_ops_.begin());
        gate_.release();
        op_results results{};
        if (unblocked_.try_acquire_for(1s))
        {
            results = unblock_results_;
        }
        else
        {
            results.fill(-ETIMEDOUT);
        }
        return results;
    }

    /// @brief Cancels the transfer from the calling thread, instead of the c2usb thread.
    int16_t cancel_from_caller(bool in)
    {
        caller_thread_ = k_current_get();
        return int16_t(cancel_ep(ephs_[in ? 1 : 0]).to_int());
    }

    /// @brief Keeps the current endpoint handles, as an application thread that loaded them
    ///        before the configuration changed.
    void keep_handles() { kept_ephs_ = ephs_; }
    [[nodiscard]] usb::df::ep_handle kept_handle(bool in) const { return kept_ephs_[in ? 1 : 0]; }
    /// @brief Sends on the kept IN handle from the calling thread.
    int16_t send_on_kept_handle()
    {
        return int16_t(
            send_ep(kept_ephs_[1], std::span<const uint8_t>(tx_.data(), tx_len_)).to_int());
    }
    /// @brief Cancels the transfer of a kept handle from the calling thread.
    int16_t cancel_on_kept_handle(bool in) { return int16_t(cancel_ep(kept_handle(in)).to_int()); }
    /// @brief Halts the endpoint of a kept handle from the calling thread.
    int16_t stall_on_kept_handle(bool in)
    {
        return int16_t(stall_ep(kept_handle(in), true).to_int());
    }
    [[nodiscard]] std::span<const uint8_t> text_data() const { return {tx_.data(), tx_len_}; }
    [[nodiscard]] std::span<uint8_t> rx_data() { return rx_; }

    void reset()
    {
        caller_thread_ = nullptr;
        resubmit_on_cancel_ = false;
        close_on_cancel_ = false;
        block_in_ = false;
        unblock_ops_ = {};
    }

  private:
    int16_t run(op o)
    {
        switch (o)
        {
        case op::SEND:
            return int16_t(
                send_ep(ephs_[1], std::span<const uint8_t>(tx_.data(), tx_len_)).to_int());
        case op::RECEIVE:
            return int16_t(receive_ep(ephs_[0], rx_).to_int());
        case op::CANCEL_IN:
            return int16_t(cancel_ep(ephs_[1]).to_int());
        case op::CANCEL_OUT:
            return int16_t(cancel_ep(ephs_[0]).to_int());
        case op::STALL_IN:
            return int16_t(stall_ep(ephs_[1], true).to_int());
        case op::STALL_OUT:
            return int16_t(stall_ep(ephs_[0], true).to_int());
        case op::UNSTALL_IN:
            return int16_t(stall_ep(ephs_[1], false).to_int());
        case op::UNSTALL_OUT:
            return int16_t(stall_ep(ephs_[0], false).to_int());
        default:
            return 0;
        }
    }
    template <typename T>
    op_results run_all(const T& ops)
    {
        op_results results{};
        for (size_t i = 0; i < ops.size(); ++i)
        {
            results[i] = run(ops[i]);
        }
        return results;
    }

    void describe_config(const usb::df::config::interface& iface, uint8_t if_index,
                         usb::df::buffer& buffer) const override
    {
        auto* iface_desc = buffer.allocate<usb::standard::descriptor::interface>();
        iface_desc->bInterfaceNumber = if_index;
        iface_desc->bInterfaceClass = 0xff;
        iface_desc->iInterface = name_istring();
        iface_desc->bNumEndpoints = describe_endpoints(iface, buffer);
    }

    void enable(const usb::df::config::interface& iface, [[maybe_unused]] uint8_t alt_sel) override
    {
        open_eps(iface.endpoints(), ephs_);
        // keep a receive pending, so a reconfiguration has a transfer to abort
        [[maybe_unused]] auto ret = receive_ep(ephs_[0], rx_);
        assert(ret == usb::result::ok);
    }

    void disable([[maybe_unused]] const usb::df::config::interface& iface) override
    {
        close_eps(ephs_);
    }

    void control_request(usb::df::message& msg,
                         [[maybe_unused]] const usb::df::config::interface& iface) override
    {
        const auto& req = msg.request();
        if ((req.type() == usb::control::request::type::VENDOR) and
            (req.code() == VENDOR_WRITE_TARGET) and (req.direction() == usb::direction::OUT) and
            (req.wLength == TARGET_SIZE) and (msg.data().size() == TARGET_SIZE))
        {
            target_.fill(TARGET_GUARD);
            std::copy_n(msg.data().data(), TARGET_SIZE, target_.begin());
            return msg.confirm();
        }
        if ((req.type() == usb::control::request::type::VENDOR) and
            (req.code() == VENDOR_READ_TARGET) and (req.direction() == usb::direction::IN))
        {
            return msg.send(target_);
        }
        if ((req.type() == usb::control::request::type::VENDOR) and
            (req.code() == VENDOR_WRITE_LARGE) and (req.direction() == usb::direction::OUT) and
            (req.wLength == uint16_t(req.wValue)) and (req.wLength <= LARGE_MAX))
        {
            large_size_ = msg.data().size();
            large_.fill(TARGET_GUARD);
            std::copy_n(msg.data().data(), large_size_, large_.begin());
            return msg.confirm();
        }
        if ((req.type() == usb::control::request::type::VENDOR) and
            (req.code() == VENDOR_READ_EMPTY) and (req.direction() == usb::direction::IN))
        {
            return msg.send_data({});
        }
        if ((req.type() == usb::control::request::type::VENDOR) and (req.code() == VENDOR_NOTIFY))
        {
            msg.notify_completion(*this);
            if (req.direction() == usb::direction::IN)
            {
                return msg.send_value(uint32_t(0x12345678));
            }
            return msg.confirm();
        }
        if ((req.type() == usb::control::request::type::VENDOR) and
            (req.code() == VENDOR_READ_COMPLETIONS) and (req.direction() == usb::direction::IN))
        {
            counts_reply_ = counts_;
            counts_ = {};
            return msg.send(counts_reply_);
        }
        if ((req.type() == usb::control::request::type::VENDOR) and
            (req.code() == VENDOR_READ_LARGE) and (req.direction() == usb::direction::IN))
        {
            // sent from a member: the data stage runs after this returns
            large_result_ = {};
            for (size_t i = 0; i < large_size_; ++i)
            {
                large_result_.sum += large_[i];
            }
            large_result_.guard_ok = std::all_of(large_.begin() + large_size_, large_.end(),
                                                 [](uint8_t b) { return b == TARGET_GUARD; });
            return msg.send(large_result_);
        }
        if ((req.type() != usb::control::request::type::VENDOR) or (req.code() != VENDOR_RUN_OPS) or
            (req.direction() != usb::direction::IN) or (req.wLength < sizeof(results_)))
        {
            return msg.reject();
        }
        std::array<op, MAX_OPS> ops{};
        for (size_t i = 0; i < ops.size(); ++i)
        {
            ops[i] = op((uint16_t(req.wValue) >> (i * 4)) & 0xf);
        }
        results_ = run_all(ops);
        msg.send(results_);
    }

    void control_complete(const usb::df::message& msg, bool success) override
    {
        const auto& req = msg.request();
        if ((req.type() != usb::control::request::type::VENDOR) or (req.code() != VENDOR_NOTIFY))
        {
            counts_.other_request++;
        }
        else if (success)
        {
            counts_.completed++;
        }
        else
        {
            counts_.aborted++;
        }
    }

    void ep_callback(const usb::df::transfer& xfer) override
    {
        completion c{.in = xfer.endpoint() == ephs_[1],
                     .valid_handle = xfer.endpoint().valid() and ((xfer.endpoint() == ephs_[0]) or
                                                                  (xfer.endpoint() == ephs_[1])),
                     .in_caller_thread = k_current_get() == caller_thread_.load(),
                     .result = int16_t(xfer.get_result().to_int()),
                     .size = xfer.size()};
        std::memcpy(c.data.data(), xfer.data(), std::min<size_t>(xfer.size(), c.data.size()));
        if (xfer.cancelled() and resubmit_on_cancel_)
        {
            c.resubmit = run(c.in ? op::SEND : op::RECEIVE);
        }
        if (xfer.cancelled() and close_on_cancel_)
        {
            // a copy, the closing in progress resets the member
            auto eph = xfer.endpoint();
            close_ep(eph);
            c.resubmit = 0;
        }
        LOG_DBG("%s completion: %d, %u bytes", c.in ? "IN" : "OUT", c.result, c.size);
        if (k_msgq_put(&completions, &c, K_NO_WAIT) != 0)
        {
            LOG_ERR("completion record queue is full");
        }

        if (c.in and xfer.success() and block_in_.exchange(false))
        {
            blocked_.release();
            if (gate_.try_acquire_for(2s))
            {
                unblock_results_ = run_all(unblock_ops_);
                unblocked_.release();
            }
        }
    }

    std::array<usb::df::ep_handle, 2> ephs_{};
    std::array<usb::df::ep_handle, 2> kept_ephs_{};
    std::array<uint8_t, 512> rx_{};
    std::array<uint8_t, 64> tx_{};
    size_t tx_len_{};
    op_results results_{};
    bool resubmit_on_cancel_{};
    std::atomic<k_tid_t> caller_thread_{};
    std::atomic<bool> block_in_{};
    zephyr::binary_semaphore blocked_{0};
    zephyr::binary_semaphore gate_{0};
    zephyr::binary_semaphore unblocked_{0};
    std::array<op, MAX_OPS> unblock_ops_{};
    op_results unblock_results_{};
    alignas(4) target_area target_{};
    std::array<uint8_t, LARGE_MAX + 16> large_{};
    size_t large_size_{};
    large_result large_result_{};
    completion_counts counts_{};
    completion_counts counts_reply_{};
    bool close_on_cancel_{};
};

endpoint_test_function& test_function()
{
    static endpoint_test_function fn;
    return fn;
}

constexpr usb::endpoint::address STREAM_OUT{0x02};
constexpr usb::endpoint::address STREAM_IN{0x82};
constexpr usb::endpoint::address PLAIN_IN{0x83};

/// @brief What a test stream was told by the MAC.
struct stream_event
{
    enum class kind : uint8_t
    {
        ATTACH,
        DETACH,
        COMPLETE,
    };
    kind what{};
    bool in{};
    bool current_handle{}; // the transfer's handle is the one of the attachment
    uint8_t alt_setting{};
    int16_t result{};
    int16_t resubmit{NOT_ATTEMPTED};
    uint16_t size{};
    std::array<uint8_t, 16> data{};

    [[nodiscard]] std::string_view text() const
    {
        return {reinterpret_cast<const char*>(data.data()), std::min<size_t>(size, data.size())};
    }
};

K_MSGQ_DEFINE(stream_events, sizeof(stream_event), 16, alignof(stream_event));

/// @brief A minimal stream for testing the MAC's stream plumbing: one transfer at a time, its
///        in-flight flag is its claim. The OUT stream arms a receive when it's attached, and
///        can re-arm and echo what it received on another stream, from its completion.
class test_stream : public usb::df::stream::base
{
  public:
    explicit test_stream(bool in)
        : in_(in)
    {}

    // the following settings are made by the test thread, while the c2usb thread is idle

    /// @brief An OUT stream receives again after each successful completion.
    void set_rearm(bool rearm) { rearm_ = rearm; }
    /// @brief An OUT stream sends what it received on the target stream.
    void set_echo(test_stream* target) { echo_ = target; }
    /// @brief The cancellations submit a new transfer.
    void set_resubmit_on_cancel(bool resubmit) { resubmit_on_cancel_ = resubmit; }
    void reset()
    {
        rearm_ = false;
        echo_ = nullptr;
        resubmit_on_cancel_ = false;
    }

    /// @brief Sends the text, from any thread.
    int16_t send(std::string_view text)
    {
        const auto size = std::min(text.size(), tx_.size());
        if (in_flight_.exchange(true))
        {
            return int16_t(usb::result(usb::result::device_or_resource_busy).to_int());
        }
        std::memcpy(tx_.data(), text.data(), size);
        return submit_claimed(handle(), {tx_.data(), size});
    }
    /// @brief Starts receiving, from any thread.
    int16_t receive()
    {
        if (in_flight_.exchange(true))
        {
            return int16_t(usb::result(usb::result::device_or_resource_busy).to_int());
        }
        return submit_claimed(handle(), rx_);
    }
    /// @brief Submits with the given handle, e.g. one of a previous attachment.
    int16_t submit_with(usb::df::ep_handle eph)
    {
        if (in_flight_.exchange(true))
        {
            return int16_t(usb::result(usb::result::device_or_resource_busy).to_int());
        }
        return submit_claimed(eph, in_ ? std::span<uint8_t>(tx_) : std::span<uint8_t>(rx_));
    }

    [[nodiscard]] usb::df::ep_handle handle() const { return eph_.load(); }
    [[nodiscard]] bool in_flight() const override { return in_flight_.load(); }

    void attach(usb::df::mac& m, usb::df::ep_handle eph, const usb::df::config::endpoint&,
                uint8_t alt_setting) override
    {
        mac_.store(&m);
        eph_.store(eph);
        record({.what = stream_event::kind::ATTACH, .alt_setting = alt_setting});
        if (not in_)
        {
            // submitting from attach() works: the endpoint is open by then
            [[maybe_unused]] auto ret = receive();
            __ASSERT(ret == 0, "Receive from attach() failed: %d", ret);
        }
    }
    void detach() override
    {
        record({.what = stream_event::kind::DETACH});
        eph_.store({});
    }
    void complete(const usb::df::transfer& t) override
    {
        // the stream's claim ends with its transfer, the MAC doesn't hold one
        in_flight_.store(false);
        stream_event e{.what = stream_event::kind::COMPLETE,
                       .current_handle = t.endpoint() == eph_.load(),
                       .result = int16_t(t.get_result().to_int()),
                       .size = t.size()};
        std::memcpy(e.data.data(), t.data(), std::min<size_t>(t.size(), e.data.size()));
        if (t.cancelled() and resubmit_on_cancel_)
        {
            e.resubmit = in_ ? send(e.text()) : receive();
        }
        else if (t.success() and not in_)
        {
            if (echo_ != nullptr)
            {
                e.resubmit = echo_->send(e.text());
            }
            if (rearm_)
            {
                [[maybe_unused]] auto ret = receive();
            }
        }
        record(e);
    }

  private:
    int16_t submit_claimed(usb::df::ep_handle eph, std::span<uint8_t> data)
    {
        auto* m = mac_.load();
        auto res = (m == nullptr)
                       ? usb::result(usb::result::connection_reset)
                       : submit(*m, usb::df::transfer{eph, data.data(), uint16_t(data.size())});
        if (res != usb::result::ok)
        {
            in_flight_.store(false);
        }
        return int16_t(res.to_int());
    }
    void record(stream_event e)
    {
        e.in = in_;
        if (k_msgq_put(&stream_events, &e, K_NO_WAIT) != 0)
        {
            LOG_ERR("stream event queue is full");
        }
    }

    const bool in_;
    std::atomic<usb::df::mac*> mac_{};
    std::atomic<usb::df::ep_handle> eph_{};
    std::atomic<bool> in_flight_{};
    bool rearm_{};
    bool resubmit_on_cancel_{};
    test_stream* echo_{};
    std::array<uint8_t, 512> rx_{};
    std::array<uint8_t, 64> tx_{};
};

test_stream& out_stream()
{
    static test_stream s{false};
    return s;
}
test_stream& in_stream()
{
    static test_stream s{true};
    return s;
}

K_MSGQ_DEFINE(plain_completions, sizeof(completion), 4, alignof(completion));

/// @brief Vendor function with a streamed bulk OUT and IN endpoint, and a plain bulk IN.
class stream_test_function : public usb::df::named_function
{
  public:
    stream_test_function()
        : named_function("stream-test")
    {}

    [[nodiscard]] usb::df::config::elements<4> config_entry(usb::speed speed)
    {
        return usb::df::config::to_elements(
            {usb::df::config::interface{*this},
             usb::df::config::endpoint(usb::df::config::endpoint::bulk(STREAM_OUT, speed),
                                       out_stream()),
             usb::df::config::endpoint(usb::df::config::endpoint::bulk(STREAM_IN, speed),
                                       in_stream()),
             usb::df::config::endpoint(usb::df::config::endpoint::bulk(PLAIN_IN, speed))});
    }

    // the endpoint calls of the function, from the calling thread
    [[nodiscard]] usb::df::ep_handle handle(size_t index) const { return ephs_[index]; }
    int16_t send(size_t index, std::string_view text)
    {
        return int16_t(
            send_ep(ephs_[index], std::span<const uint8_t>(
                                      reinterpret_cast<const uint8_t*>(text.data()), text.size()))
                .to_int());
    }
    int16_t receive(size_t index) { return int16_t(receive_ep(ephs_[index], rx_).to_int()); }
    int16_t cancel(size_t index) { return int16_t(cancel_ep(ephs_[index]).to_int()); }
    int16_t stall(size_t index, bool stall)
    {
        return int16_t(stall_ep(ephs_[index], stall).to_int());
    }
    /// @brief The callbacks of the streamed endpoints, which mustn't happen.
    [[nodiscard]] unsigned stream_callbacks() const { return stream_callbacks_.load(); }

  private:
    void describe_config(const usb::df::config::interface& iface, uint8_t if_index,
                         usb::df::buffer& buffer) const override
    {
        auto* iface_desc = buffer.allocate<usb::standard::descriptor::interface>();
        iface_desc->bInterfaceNumber = if_index;
        iface_desc->bInterfaceClass = 0xff;
        iface_desc->iInterface = name_istring();
        iface_desc->bNumEndpoints = describe_endpoints(iface, buffer);
    }

    void enable(const usb::df::config::interface& iface, uint8_t alt_sel) override
    {
        const auto eps = iface.endpoints();
        ephs_[0] = open_stream(eps[0], alt_sel);
        ephs_[1] = open_stream(eps[1], alt_sel);
        ephs_[2] = open_ep(eps[2]);
    }

    void disable([[maybe_unused]] const usb::df::config::interface& iface) override
    {
        close_stream(ephs_[0]);
        close_stream(ephs_[1]);
        close_ep(ephs_[2]);
    }

    void ep_callback(const usb::df::transfer& xfer) override
    {
        if (xfer.endpoint() != ephs_[2])
        {
            stream_callbacks_++;
            return;
        }
        completion c{.in = true,
                     .valid_handle = true,
                     .result = int16_t(xfer.get_result().to_int()),
                     .size = xfer.size()};
        std::memcpy(c.data.data(), xfer.data(), std::min<size_t>(xfer.size(), c.data.size()));
        k_msgq_put(&plain_completions, &c, K_NO_WAIT);
    }

    std::array<usb::df::ep_handle, 3> ephs_{};
    std::array<uint8_t, 512> rx_{};
    std::atomic<unsigned> stream_callbacks_{};
};

stream_test_function& stream_function()
{
    static stream_test_function fn;
    return fn;
}

template <usb::speed SPEED>
const auto& test_config()
{
    static const auto config = usb::df::config::make_config(
        usb::df::config::header(usb::df::config::power::bus(100), "ep-test"),
        test_function().config_entry(SPEED), stream_function().config_entry(SPEED));
    return config;
}

usb::df::zephyr::udc_mac& usb_mac()
{
    static usb::df::zephyr::udc_mac mac{DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), 512};
    return mac;
}

std::optional<usb::df::device_instance<usb::speeds(usb::speed::FULL, usb::speed::HIGH)>>&
test_device()
{
    static std::optional<usb::df::device_instance<usb::speeds(usb::speed::FULL, usb::speed::HIGH)>>
        dev;
    return dev;
}

usb::test::device* host_device{};

/// @brief Runs the operations in the c2usb thread, by sending a vendor request.
///        All the transfers that completed before it are processed by the time it returns.
op_results run_ops(std::initializer_list<op> ops)
{
    zassert_true(ops.size() <= MAX_OPS);
    uint16_t encoded = 0;
    size_t i = 0;
    for (auto o : ops)
    {
        encoded |= uint16_t(o) << (i * 4);
        i++;
    }
    const usb::control::request req{usb::direction::IN,
                                    usb::control::request::type::VENDOR,
                                    usb::control::request::recipient::INTERFACE,
                                    VENDOR_RUN_OPS,
                                    encoded,
                                    0,
                                    sizeof(op_results)};
    auto reply = host_device->control_in<op_results>(req);
    zassert_true(reply.exact_size(), "Vendor request failed");
    return **reply;
}

void sync_usb_thread()
{
    std::ignore = run_ops({});
}

void expect_ok(const op_results& results)
{
    zassert_equal(results, op_results{}, "Operations failed: %d %d %d %d", results[0], results[1],
                  results[2], results[3]);
}

void expect_no_completion(const char* when)
{
    sync_usb_thread();
    completion c;
    if (k_msgq_get(&completions, &c, K_NO_WAIT) == 0)
    {
        zassert_true(false, "Unexpected %s completion (%d, %u bytes) %s", c.in ? "IN" : "OUT",
                     c.result, c.size, when);
    }
}

completion next_completion(bool in)
{
    completion c;
    zassert_equal(k_msgq_get(&completions, &c, K_MSEC(1000)), 0, "No %s completion",
                  in ? "IN" : "OUT");
    zassert_equal(c.in, in, "Completion on the wrong endpoint");
    zassert_true(c.valid_handle, "Completion with invalid endpoint handle");
    return c;
}

completion expect_completion(bool in, std::string_view text)
{
    auto c = next_completion(in);
    zassert_equal(c.result, 0, "Transfer failed: %d", c.result);
    zassert_equal(c.size, text.size(), "Unexpected transfer size %u", c.size);
    zassert_true(c.text() == text, "Unexpected transfer data");
    return c;
}

completion expect_cancelled(bool in)
{
    auto c = next_completion(in);
    zassert_equal(c.result, CANCELLED, "Transfer isn't cancelled: %d", c.result);
    return c;
}

void host_write(std::string_view text, usb::endpoint::address addr = BULK_OUT)
{
    size_t transferred = 0;
    int err = usb::test::bulk_transfer(
        host_device, uint8_t(addr),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()),
        transferred, 1000ms);
    zassert_equal(err, 0, "Bulk OUT transfer failed: %d", err);
    zassert_equal(transferred, text.size(), "Bulk OUT transfer is incomplete");
}

void host_read_expect(std::string_view text, usb::endpoint::address addr = BULK_IN)
{
    std::array<uint8_t, 64> data{};
    size_t transferred = 0;
    int err = usb::test::bulk_transfer(host_device, uint8_t(addr), std::span<uint8_t>(data),
                                       transferred, 1000ms);
    zassert_equal(err, 0, "Bulk IN transfer failed: %d", err);
    zassert_true(std::string_view(reinterpret_cast<const char*>(data.data()), transferred) == text,
                 "Bulk IN received unexpected data");
}

void reconfigure()
{
    zassert_true(host_device->set_configuration(1), "Failed to set configuration");
}

void deconfigure()
{
    zassert_true(host_device->set_configuration(0), "Failed to clear configuration");
}

/// @brief GET_CONFIGURATION: the configuration value, or -1 if the request fails.
///        Like the vendor request, its reply tells that the transfers before it are processed,
///        and it works while the device isn't configured.
int host_configuration()
{
    using namespace usb::standard::device;
    auto value = host_device->control_in<uint8_t>({GET_CONFIGURATION, 0, 0, 1});
    if (not value.exact_size())
    {
        return -1;
    }
    return **value;
}

bool host_halt(usb::endpoint::address addr, bool halt)
{
    using namespace usb::standard::endpoint;
    return host_device->control_out(
        {halt ? SET_FEATURE : CLEAR_FEATURE, uint16_t(feature::HALT), uint8_t(addr)});
}

/// @brief GET_STATUS(endpoint): the halt bit, or -1 if the request fails.
int host_halted(usb::endpoint::address addr)
{
    using namespace usb::standard::endpoint;
    auto status = host_device->control_in<uint16_t>({GET_STATUS, 0, uint8_t(addr), 2});
    if (not status.exact_size())
    {
        return -1;
    }
    return **status & 1;
}

int host_read_error()
{
    std::array<uint8_t, 64> data{};
    size_t transferred = 0;
    return usb::test::bulk_transfer(host_device, uint8_t(BULK_IN), std::span<uint8_t>(data),
                                    transferred, 300ms);
}

stream_event next_stream_event(stream_event::kind what, bool in)
{
    stream_event e;
    zassert_equal(k_msgq_get(&stream_events, &e, K_MSEC(1000)), 0, "No %s stream event",
                  in ? "IN" : "OUT");
    zassert_equal(e.what, what, "Unexpected %s stream event %u", in ? "IN" : "OUT",
                  unsigned(e.what));
    zassert_equal(e.in, in, "Stream event of the other stream");
    return e;
}

stream_event expect_stream_completion(bool in, std::string_view text)
{
    auto e = next_stream_event(stream_event::kind::COMPLETE, in);
    zassert_true(e.current_handle, "Stream completion with another handle");
    zassert_equal(e.result, 0, "Stream transfer failed: %d", e.result);
    zassert_true(e.text() == text, "Unexpected stream transfer data");
    return e;
}

stream_event expect_stream_cancelled(bool in)
{
    auto e = next_stream_event(stream_event::kind::COMPLETE, in);
    zassert_true(e.current_handle, "Stream cancellation with another handle");
    zassert_equal(e.result, CANCELLED, "Stream transfer isn't cancelled: %d", e.result);
    return e;
}

void expect_no_stream_event(const char* when)
{
    sync_usb_thread();
    stream_event e;
    if (k_msgq_get(&stream_events, &e, K_NO_WAIT) == 0)
    {
        zassert_true(false, "Unexpected %s stream event %u (%d) %s", e.in ? "IN" : "OUT",
                     unsigned(e.what), e.result, when);
    }
    zassert_equal(stream_function().stream_callbacks(), 0,
                  "A streamed endpoint's transfer reached ep_callback()");
    completion c;
    zassert_not_equal(k_msgq_get(&completions, &c, K_NO_WAIT), 0,
                      "Unexpected completion of the plain function %s", when);
}

/// @brief Reconfigures, so the streams start fresh: OUT armed (from its attach), IN idle.
void stream_before()
{
    out_stream().reset();
    in_stream().reset();
    reconfigure();
    sync_usb_thread();
    k_msgq_purge(&stream_events);
    k_msgq_purge(&completions);
    k_msgq_purge(&plain_completions);
}

} // namespace

ZTEST(c2usb_usb_endpoint_virtual, test_stream_open_attaches_close_detaches)
{
    stream_before();
    reconfigure();
    // the close cancels the OUT stream's armed receive while it's attached, then detaches;
    // the open attaches once the endpoint is open: the OUT stream arms from attach()
    expect_stream_cancelled(false);
    next_stream_event(stream_event::kind::DETACH, false);
    next_stream_event(stream_event::kind::DETACH, true);
    auto out = next_stream_event(stream_event::kind::ATTACH, false);
    zassert_equal(out.alt_setting, 0);
    next_stream_event(stream_event::kind::ATTACH, true);
    k_msgq_purge(&completions);
    expect_no_stream_event("after the reconfiguration");
    zassert_equal(out_stream().handle(), stream_function().handle(0), "OUT stream handle");
    zassert_equal(in_stream().handle(), stream_function().handle(1), "IN stream handle");

    // deconfiguring detaches, without attaching again
    deconfigure();
    expect_stream_cancelled(false);
    next_stream_event(stream_event::kind::DETACH, false);
    next_stream_event(stream_event::kind::DETACH, true);
    zassert_false(out_stream().handle().valid(), "OUT stream still has a handle");
    k_msgq_purge(&completions);
    zassert_equal(host_configuration(), 0, "The device is configured");
    stream_event e;
    zassert_not_equal(k_msgq_get(&stream_events, &e, K_NO_WAIT), 0, "Unexpected stream event");
}

ZTEST(c2usb_usb_endpoint_virtual, test_stream_completions_reach_stream)
{
    stream_before();
    out_stream().set_echo(&in_stream());
    out_stream().set_rearm(true);
    host_write("echo", STREAM_OUT);
    auto e = expect_stream_completion(false, "echo");
    zassert_equal(e.resubmit, 0, "Echo from the completion failed: %d", e.resubmit);
    host_read_expect("echo", STREAM_IN);
    expect_stream_completion(true, "echo");

    // the OUT stream re-armed from its completion
    host_write("again", STREAM_OUT);
    expect_stream_completion(false, "again");
    host_read_expect("again", STREAM_IN);
    expect_stream_completion(true, "again");
    expect_no_stream_event("after the echoes");
}

ZTEST(c2usb_usb_endpoint_virtual, test_stream_rejects_direct_transfers)
{
    stream_before();
    const int16_t not_permitted =
        int16_t(usb::result(usb::result::operation_not_permitted).to_int());
    // the OUT stream's receive is pending, the IN stream is idle: refused either way
    zassert_equal(stream_function().receive(0), not_permitted, "Direct receive on a stream");
    zassert_equal(stream_function().send(1, "direct"), not_permitted, "Direct send on a stream");
    expect_no_stream_event("after the refused transfers");

    // the refusals left no claim behind: the stream sends, and so does the plain endpoint
    zassert_equal(in_stream().send("streamed"), 0, "Stream send failed");
    zassert_equal(stream_function().send(2, "plain"), 0, "Plain send failed");
    host_read_expect("plain", PLAIN_IN);
    host_read_expect("streamed", STREAM_IN);
    expect_stream_completion(true, "streamed");
    completion c;
    zassert_equal(k_msgq_get(&plain_completions, &c, K_MSEC(1000)), 0, "No plain completion");
    zassert_equal(c.result, 0, "Plain transfer failed: %d", c.result);
    zassert_true(c.text() == "plain", "Unexpected plain transfer data");

    // the streamed endpoint's completion didn't touch the busy flag: the plain one sends again
    zassert_equal(stream_function().send(2, "plain2"), 0, "Plain send failed");
    host_read_expect("plain2", PLAIN_IN);
    zassert_equal(k_msgq_get(&plain_completions, &c, K_MSEC(1000)), 0, "No plain completion");
    // and the received data is still the stream's
    host_write("still-stream", STREAM_OUT);
    expect_stream_completion(false, "still-stream");
    expect_no_stream_event("after the transfers");
}

ZTEST(c2usb_usb_endpoint_virtual, test_stream_cancel_reaches_stream)
{
    stream_before();
    // cancelled from the test thread: reported in the c2usb thread, to the attached stream,
    // which may submit again from it
    out_stream().set_resubmit_on_cancel(true);
    zassert_equal(stream_function().cancel(0), 0, "Cancel failed");
    auto e = expect_stream_cancelled(false);
    zassert_equal(e.resubmit, 0, "Receive in the cancellation failed: %d", e.resubmit);
    out_stream().set_resubmit_on_cancel(false);
    expect_no_stream_event("after the cancellation");

    host_write("resubmitted", STREAM_OUT);
    expect_stream_completion(false, "resubmitted");

    zassert_equal(in_stream().send("cancelled"), 0, "Stream send failed");
    zassert_equal(stream_function().cancel(1), 0, "Cancel failed");
    expect_stream_cancelled(true);
    expect_no_stream_event("after the IN cancellation");
}

ZTEST(c2usb_usb_endpoint_virtual, test_stream_close_refuses_resubmit)
{
    stream_before();
    zassert_equal(in_stream().send("closing"), 0, "Stream send failed");
    out_stream().set_resubmit_on_cancel(true);
    in_stream().set_resubmit_on_cancel(true);
    reconfigure();
    out_stream().set_resubmit_on_cancel(false);
    in_stream().set_resubmit_on_cancel(false);
    // the closing endpoint's cancellations reach the stream before it's detached, and the
    // stream can't submit on it any more
    auto out = expect_stream_cancelled(false);
    zassert_equal(out.resubmit, CONNECTION_RESET, "Receive in the close: %d", out.resubmit);
    next_stream_event(stream_event::kind::DETACH, false);
    auto in = expect_stream_cancelled(true);
    zassert_equal(in.resubmit, CONNECTION_RESET, "Send in the close: %d", in.resubmit);
    next_stream_event(stream_event::kind::DETACH, true);
    next_stream_event(stream_event::kind::ATTACH, false);
    next_stream_event(stream_event::kind::ATTACH, true);
    k_msgq_purge(&completions);
    expect_no_stream_event("after the reconfiguration");

    host_write("reattached", STREAM_OUT);
    expect_stream_completion(false, "reattached");
}

ZTEST(c2usb_usb_endpoint_virtual, test_stream_stall_aborts_transfer_in_flight)
{
    stream_before();
    // the host halts the OUT endpoint while the stream's receive is pending: the port asks the
    // stream whether it has a transfer in flight, and aborts it
    zassert_true(host_halt(STREAM_OUT, true), "SET_FEATURE(ENDPOINT_HALT) failed");
    expect_stream_cancelled(false);
    expect_no_stream_event("after the halt");
    zassert_equal(host_halted(STREAM_OUT), 1, "Endpoint isn't reported halted");
    zassert_true(host_halt(STREAM_OUT, false), "CLEAR_FEATURE(ENDPOINT_HALT) failed");
    zassert_equal(out_stream().receive(), 0, "Receive after the halt failed");
    host_write("after-halt", STREAM_OUT);
    expect_stream_completion(false, "after-halt");

    // the function halts the IN endpoint while the stream's send is pending
    zassert_equal(in_stream().send("halted"), 0, "Stream send failed");
    zassert_equal(stream_function().stall(1, true), 0, "Stall failed");
    expect_stream_cancelled(true);
    zassert_equal(host_halted(STREAM_IN), 1, "Endpoint isn't reported halted");
    zassert_equal(stream_function().stall(1, false), 0, "Unstall failed");
    zassert_equal(in_stream().send("unhalted"), 0, "Stream send failed");
    host_read_expect("unhalted", STREAM_IN);
    expect_stream_completion(true, "unhalted");
    expect_no_stream_event("after the halts");
}

ZTEST(c2usb_usb_endpoint_virtual, test_stream_stale_handle_after_reconfigure)
{
    stream_before();
    // a stream that kept the handle of its previous attachment (e.g. a late submitter)
    const auto old_handle = in_stream().handle();
    reconfigure();
    k_msgq_purge(&stream_events);
    k_msgq_purge(&completions);
    zassert_not_equal(in_stream().handle(), old_handle, "The handle didn't change");
    zassert_equal(in_stream().submit_with(old_handle), CONNECTION_RESET,
                  "Stream submit with a stale handle");
    expect_no_stream_event("after the stale submit");

    // the refusal left the stream free, and its current handle works
    zassert_equal(in_stream().send("fresh"), 0, "Stream send failed");
    host_read_expect("fresh", STREAM_IN);
    expect_stream_completion(true, "fresh");
    expect_no_stream_event("after the send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_reconfigure_cancels_pending_receive)
{
    // the OUT receive armed in enable() is cancelled by the endpoint closing
    reconfigure();
    expect_cancelled(false);
    expect_no_completion("after the cancelled receive");

    host_write("after-reconfig");
    expect_completion(false, "after-reconfig");
    expect_no_completion("after the first receive");
}

ZTEST(c2usb_usb_endpoint_virtual, test_reconfigure_cancels_pending_send)
{
    test_function().set_text("stale-in");
    expect_ok(run_ops({op::SEND}));
    reconfigure();
    // the endpoints are closed in order
    expect_cancelled(false);
    expect_cancelled(true);
    expect_no_completion("after the cancelled transfers");

    test_function().set_text("fresh-in");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("fresh-in");
    expect_completion(true, "fresh-in");
    expect_no_completion("after the send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_close_refuses_transfer_in_cancellation)
{
    test_function().set_text("closing");
    expect_ok(run_ops({op::SEND}));
    test_function().set_resubmit_on_cancel(true);
    reconfigure();
    test_function().set_resubmit_on_cancel(false);
    // the handle is still valid in the callback, but no new transfer can be started
    auto out = expect_cancelled(false);
    zassert_equal(out.resubmit, CONNECTION_RESET, "Receive in the callback: %d", out.resubmit);
    auto in = expect_cancelled(true);
    zassert_equal(in.resubmit, CONNECTION_RESET, "Send in the callback: %d", in.resubmit);
    expect_no_completion("after the cancelled transfers");

    // the receive armed by enable() works
    host_write("reopened");
    expect_completion(false, "reopened");
    expect_no_completion("after the receive");
}

ZTEST(c2usb_usb_endpoint_virtual, test_stale_handle_after_reconfigure)
{
    // An application thread loaded the IN handle, and the host reconfigured the device before
    // the thread used it. The endpoint is reopened at the same address, for the same function,
    // but the configuration changed: the stale handle mustn't submit on the new endpoint.
    test_function().keep_handles();
    reconfigure();
    expect_cancelled(false);
    expect_no_completion("after the cancelled receive");

    test_function().set_text("stale-handle");
    auto result = test_function().send_on_kept_handle();
    zassert_equal(result, CONNECTION_RESET, "Send on a stale handle: %d", result);
    expect_no_completion("after the stale send");

    // the stale call left the endpoint free: the new handle sends
    test_function().set_text("fresh-handle");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("fresh-handle");
    expect_completion(true, "fresh-handle");
    expect_no_completion("after the send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_stale_handle_cancel_and_stall)
{
    // As test_stale_handle_after_reconfigure, for the calls that act on the endpoint without
    // a transfer: they mustn't cancel or halt the reopened endpoint.
    test_function().keep_handles();
    reconfigure();
    expect_cancelled(false);
    expect_no_completion("after the cancelled receive");

    auto cancelled = test_function().cancel_on_kept_handle(false);
    zassert_equal(cancelled, CONNECTION_RESET, "Cancel on a stale handle: %d", cancelled);
    expect_no_completion("after the stale cancel");

    auto stalled = test_function().stall_on_kept_handle(true);
    zassert_equal(stalled, CONNECTION_RESET, "Stall on a stale handle: %d", stalled);
    zassert_equal(host_halted(BULK_IN), 0, "The reopened IN endpoint is halted");

    // the receive armed by enable() is intact
    host_write("not-cancelled");
    expect_completion(false, "not-cancelled");
    expect_no_completion("after the receive");
}

ZTEST(c2usb_usb_endpoint_virtual, test_endpoint_calls_after_deconfigure)
{
    // An application thread passed the function's configured() check, then the host
    // deconfigured the device before the thread reached the MAC. The MAC gets the handles of
    // the closed endpoints, whose resources were released by the deconfiguration.
    test_function().keep_handles();
    deconfigure();
    expect_cancelled(false);

    auto& mac = static_cast<usb::df::mac&>(usb_mac());
    test_function().set_text("deconfigured");
    auto data = test_function().text_data();
    auto sent = mac.ep_send(usb::df::transfer{test_function().kept_handle(true), data.data(),
                                              static_cast<uint16_t>(data.size())});
    zassert_equal(sent, usb::result::connection_reset, "Send after deconfiguring: %d",
                  sent.to_int());
    auto rx = test_function().rx_data();
    auto received = mac.ep_receive(usb::df::transfer{test_function().kept_handle(false), rx.data(),
                                                     static_cast<uint16_t>(rx.size())});
    zassert_equal(received, usb::result::connection_reset, "Receive after deconfiguring: %d",
                  received.to_int());
    // nothing to cancel, but the call must not touch released resources either
    std::ignore = mac.ep_cancel(test_function().kept_handle(true));
    // the vendor request needs the interface, this one is answered while deconfigured
    zassert_equal(host_configuration(), 0, "The device is configured");
    completion c;
    zassert_not_equal(k_msgq_get(&completions, &c, K_NO_WAIT), 0,
                      "Unexpected completion after the calls on closed endpoints");

    // the refused calls left the endpoints free: after configuring, both directions work
    reconfigure();
    expect_no_completion("after configuring");
    host_write("configured");
    expect_completion(false, "configured");
    test_function().set_text("configured");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("configured");
    expect_completion(true, "configured");
    expect_no_completion("after the transfers");
}

ZTEST(c2usb_usb_endpoint_virtual, test_cancel_idle_endpoint)
{
    expect_ok(run_ops({op::CANCEL_IN}));
    expect_no_completion("of the idle endpoint");
}

ZTEST(c2usb_usb_endpoint_virtual, test_cancel_send_then_send_again)
{
    test_function().set_text("cancelled");
    expect_ok(run_ops({op::SEND, op::CANCEL_IN}));
    auto c = expect_cancelled(true);
    zassert_true(c.text() == "cancelled", "Unexpected cancelled transfer data");
    expect_no_completion("after the cancelled send");

    test_function().set_text("resent");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("resent");
    expect_completion(true, "resent");
    expect_no_completion("after the send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_cancel_receive_then_receive_again)
{
    expect_ok(run_ops({op::CANCEL_OUT, op::RECEIVE}));
    expect_cancelled(false);
    expect_no_completion("after the cancelled receive");

    host_write("after-cancel");
    expect_completion(false, "after-cancel");
    expect_no_completion("after the receive");
}

ZTEST(c2usb_usb_endpoint_virtual, test_cancel_allows_transfer_in_cancellation)
{
    test_function().set_text("resubmitted");
    test_function().set_resubmit_on_cancel(true);
    auto results = run_ops({op::SEND, op::CANCEL_IN});
    test_function().set_resubmit_on_cancel(false);
    expect_ok(results);
    auto c = expect_cancelled(true);
    zassert_equal(c.resubmit, 0, "Send in the callback: %d", c.resubmit);
    expect_no_completion("after the cancelled send");

    host_read_expect("resubmitted");
    expect_completion(true, "resubmitted");
    expect_no_completion("after the send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_cancel_reports_queued_completion_once)
{
    // The c2usb thread is blocked in an IN completion, while the host completes the pending
    // receive, so its completion waits in the FIFO when the receive is cancelled.
    test_function().set_text("trigger");
    test_function().block_next_in_completion();
    expect_ok(run_ops({op::SEND}));
    host_read_expect("trigger");
    zassert_true(test_function().wait_blocked(), "c2usb thread didn't block");

    host_write("queued");
    expect_ok(test_function().unblock({op::CANCEL_OUT, op::RECEIVE}));
    expect_completion(true, "trigger");
    expect_cancelled(false);
    expect_no_completion("of the cancelled, already completed receive");

    host_write("kept");
    expect_completion(false, "kept");
    expect_no_completion("after the receive");
}

ZTEST(c2usb_usb_endpoint_virtual, test_cancel_send_from_other_thread)
{
    test_function().set_text("async-in");
    expect_ok(run_ops({op::SEND}));
    zassert_equal(test_function().cancel_from_caller(true), 0, "Cancel failed");
    auto c = expect_cancelled(true);
    zassert_false(c.in_caller_thread, "Cancellation delivered in the calling thread");
    expect_no_completion("after the cancelled send");

    test_function().set_text("after-async");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("after-async");
    expect_completion(true, "after-async");
    expect_no_completion("after the send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_cancel_receive_from_other_thread)
{
    zassert_equal(test_function().cancel_from_caller(false), 0, "Cancel failed");
    auto c = expect_cancelled(false);
    zassert_false(c.in_caller_thread, "Cancellation delivered in the calling thread");
    expect_no_completion("after the cancelled receive");

    // the endpoint is free by the time the c2usb thread processes the next request
    expect_ok(run_ops({op::RECEIVE}));
    host_write("after-async");
    expect_completion(false, "after-async");
    expect_no_completion("after the receive");
}

ZTEST(c2usb_usb_endpoint_virtual, test_cancel_from_other_thread_after_completion)
{
    // The c2usb thread is blocked delivering the IN completion, while the OUT completion waits
    // in the FIFO. Cancelling either from another thread is too late: they are reported as
    // completed, and only once.
    test_function().set_text("trigger");
    test_function().block_next_in_completion();
    expect_ok(run_ops({op::SEND}));
    host_read_expect("trigger");
    zassert_true(test_function().wait_blocked(), "c2usb thread didn't block");
    host_write("completed");

    zassert_equal(test_function().cancel_from_caller(true), 0, "IN cancel failed");
    zassert_equal(test_function().cancel_from_caller(false), 0, "OUT cancel failed");
    expect_ok(test_function().unblock({}));
    expect_completion(true, "trigger");
    expect_completion(false, "completed");
    expect_no_completion("of the transfers that completed before the cancellation");
}

ZTEST(c2usb_usb_endpoint_virtual, test_send_while_busy)
{
    test_function().set_text("first");
    auto results = run_ops({op::SEND, op::SEND});
    zassert_equal(results[0], 0, "First send failed: %d", results[0]);
    zassert_equal(results[1], int16_t(usb::result(usb::result::device_or_resource_busy).to_int()),
                  "Second send while busy: %d", results[1]);
    host_read_expect("first");
    expect_completion(true, "first");
    expect_no_completion("after the one send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_receive_while_busy)
{
    // the receive armed by test_before() is pending
    auto results = run_ops({op::RECEIVE});
    zassert_equal(results[0], int16_t(usb::result(usb::result::device_or_resource_busy).to_int()),
                  "Second receive while busy: %d", results[0]);
    host_write("one");
    expect_completion(false, "one");
    expect_no_completion("after the one receive");
}

ZTEST(c2usb_usb_endpoint_virtual, test_zero_length_send)
{
    test_function().set_text("");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("");
    expect_completion(true, "");
    expect_no_completion("after the zero length send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_host_halt_cancels_pending_send)
{
    test_function().set_text("halted");
    expect_ok(run_ops({op::SEND}));
    zassert_true(host_halt(BULK_IN, true), "SET_FEATURE(ENDPOINT_HALT) failed");
    auto c = expect_cancelled(true);
    zassert_true(c.text() == "halted", "Unexpected cancelled transfer data");
    expect_no_completion("after the halt");
    zassert_equal(host_halted(BULK_IN), 1, "Endpoint isn't reported halted");
    zassert_equal(host_halted(BULK_OUT), 0, "Other endpoint is reported halted");

    zassert_true(host_halt(BULK_IN, false), "CLEAR_FEATURE(ENDPOINT_HALT) failed");
    zassert_equal(host_halted(BULK_IN), 0, "Endpoint is still reported halted");
    test_function().set_text("cleared");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("cleared");
    expect_completion(true, "cleared");
    expect_no_completion("after the send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_host_halt_cancels_pending_receive)
{
    zassert_true(host_halt(BULK_OUT, true), "SET_FEATURE(ENDPOINT_HALT) failed");
    expect_cancelled(false);
    expect_no_completion("after the halt");
    zassert_equal(host_halted(BULK_OUT), 1, "Endpoint isn't reported halted");

    zassert_true(host_halt(BULK_OUT, false), "CLEAR_FEATURE(ENDPOINT_HALT) failed");
    expect_ok(run_ops({op::RECEIVE}));
    host_write("after-halt");
    expect_completion(false, "after-halt");
    expect_no_completion("after the receive");
}

ZTEST(c2usb_usb_endpoint_virtual, test_host_halt_idle_endpoint)
{
    zassert_true(host_halt(BULK_IN, true), "SET_FEATURE(ENDPOINT_HALT) failed");
    expect_no_completion("of the idle endpoint");
    zassert_equal(host_halted(BULK_IN), 1, "Endpoint isn't reported halted");
    // halting again is no change
    zassert_true(host_halt(BULK_IN, true), "SET_FEATURE(ENDPOINT_HALT) failed again");
    zassert_equal(host_halted(BULK_IN), 1, "Endpoint isn't reported halted");
    zassert_true(host_halt(BULK_IN, false), "CLEAR_FEATURE(ENDPOINT_HALT) failed");
    zassert_true(host_halt(BULK_IN, false), "CLEAR_FEATURE(ENDPOINT_HALT) failed again");
    zassert_equal(host_halted(BULK_IN), 0, "Endpoint is still reported halted");
}

ZTEST(c2usb_usb_endpoint_virtual, test_function_stall_cancels_pending_send)
{
    test_function().set_text("stalled");
    expect_ok(run_ops({op::SEND, op::STALL_IN}));
    expect_cancelled(true);
    expect_no_completion("after the stall");
    zassert_equal(host_halted(BULK_IN), 1, "Endpoint isn't reported halted");
    zassert_not_equal(host_read_error(), 0, "Bulk IN read succeeded on a halted endpoint");

    // the host clears it
    zassert_true(host_halt(BULK_IN, false), "CLEAR_FEATURE(ENDPOINT_HALT) failed");
    zassert_equal(host_halted(BULK_IN), 0, "Endpoint is still reported halted");
    test_function().set_text("resumed");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("resumed");
    expect_completion(true, "resumed");
    expect_no_completion("after the send");
}

ZTEST(c2usb_usb_endpoint_virtual, test_function_stall_cancels_pending_receive)
{
    expect_ok(run_ops({op::STALL_OUT}));
    expect_cancelled(false);
    expect_no_completion("after the stall");
    zassert_equal(host_halted(BULK_OUT), 1, "Endpoint isn't reported halted");

    // the function clears it
    expect_ok(run_ops({op::UNSTALL_OUT, op::RECEIVE}));
    zassert_equal(host_halted(BULK_OUT), 0, "Endpoint is still reported halted");
    host_write("unstalled");
    expect_completion(false, "unstalled");
    expect_no_completion("after the receive");
}

ZTEST(c2usb_usb_endpoint_virtual, test_halt_cleared_by_set_configuration)
{
    // USB 2.0 9.1.1.5: configuring the device clears the halt of its endpoints
    zassert_true(host_halt(BULK_IN, true), "SET_FEATURE(ENDPOINT_HALT) failed");
    zassert_true(host_halt(BULK_OUT, true), "SET_FEATURE(ENDPOINT_HALT) failed");
    expect_cancelled(false);
    reconfigure();
    expect_no_completion("of the reconfiguration");
    zassert_equal(host_halted(BULK_IN), 0, "IN endpoint is still reported halted");
    zassert_equal(host_halted(BULK_OUT), 0, "OUT endpoint is still reported halted");

    // and they work
    host_write("reconfigured");
    expect_completion(false, "reconfigured");
    test_function().set_text("fresh");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("fresh");
    expect_completion(true, "fresh");
    expect_no_completion("after the transfers");
}

ZTEST(c2usb_usb_endpoint_virtual, test_control_endpoint_requests)
{
    zassert_equal(host_halted(usb::endpoint::address(0x00)), 0, "EP0 OUT is reported halted");
    zassert_equal(host_halted(usb::endpoint::address(0x80)), 0, "EP0 IN is reported halted");
    // EP0 can't be halted by the host, and no endpoint 5 exists
    zassert_false(host_halt(usb::endpoint::address(0x80), true), "EP0 halt accepted");
    zassert_equal(host_halted(usb::endpoint::address(0x05)), -1, "Unknown endpoint has a status");
    zassert_false(host_halt(usb::endpoint::address(0x85), true), "Unknown endpoint halted");
    // the control pipe recovers from each refusal
    sync_usb_thread();
    expect_no_completion("of the control requests");
}

ZTEST(c2usb_usb_endpoint_virtual, test_rejected_request_recovers)
{
    const usb::control::request unknown{usb::direction::IN,
                                        usb::control::request::type::VENDOR,
                                        usb::control::request::recipient::INTERFACE,
                                        0x7f,
                                        0,
                                        0,
                                        4};
    zassert_false(host_device->control_in<uint32_t>(unknown).has_data(),
                  "Unknown request accepted");
    zassert_false(
        host_device->control_out({usb::direction::OUT, usb::control::request::type::VENDOR,
                                  usb::control::request::recipient::INTERFACE, 0x7f, 0, 0, 0}),
        "Unknown request accepted");
    test_function().set_text("still-ok");
    expect_ok(run_ops({op::SEND}));
    host_read_expect("still-ok");
    expect_completion(true, "still-ok");
}

ZTEST(c2usb_usb_endpoint_virtual, test_control_out_partial_packet)
{
    // the data stage is shorter than a packet, and the target is that short as well:
    // nothing may be written past it
    const std::array<uint8_t, TARGET_SIZE> data{1, 2, 3, 4, 5};
    zassert_true(host_device->control_out({usb::direction::OUT, usb::control::request::type::VENDOR,
                                           usb::control::request::recipient::INTERFACE,
                                           VENDOR_WRITE_TARGET, 0, 0, TARGET_SIZE},
                                          data),
                 "Control OUT failed");
    auto area = host_device->control_in<target_area>(
        {usb::direction::IN, usb::control::request::type::VENDOR,
         usb::control::request::recipient::INTERFACE, VENDOR_READ_TARGET, 0, 0,
         sizeof(target_area)});
    zassert_true(area.exact_size(), "Control IN failed");
    zassert_mem_equal(area->data(), data.data(), data.size(), "Received data differs");
    for (size_t i = TARGET_SIZE; i < area->size(); ++i)
    {
        zassert_equal((**area)[i], TARGET_GUARD, "Byte %u past the target overwritten",
                      unsigned(i));
    }
}

ZTEST(c2usb_usb_endpoint_virtual, test_close_again_from_cancellation_callback)
{
    test_function().set_text("closing");
    expect_ok(run_ops({op::SEND}));
    test_function().set_close_on_cancel(true);
    reconfigure();
    test_function().set_close_on_cancel(false);
    // closing again from the callback has no effect, each transfer is cancelled once
    auto out = expect_cancelled(false);
    zassert_equal(out.resubmit, 0, "Didn't close again");
    auto in = expect_cancelled(true);
    zassert_equal(in.resubmit, 0, "Didn't close again");
    expect_no_completion("after the cancelled transfers");

    host_write("reopened");
    expect_completion(false, "reopened");
}

/// @brief Writes size bytes of control OUT data into the large target, returns its result.
static std::optional<large_result> write_large(uint16_t size)
{
    std::array<uint8_t, LARGE_MAX> data{};
    uint32_t sum = 0;
    for (size_t i = 0; i < size; ++i)
    {
        data[i] = uint8_t(i * 7 + 1);
        sum += data[i];
    }
    const usb::control::request req{usb::direction::OUT,
                                    usb::control::request::type::VENDOR,
                                    usb::control::request::recipient::INTERFACE,
                                    VENDOR_WRITE_LARGE,
                                    size,
                                    0,
                                    size};
    // the helper sends sizeof(T), so the data goes through a span-sized buffer
    auto* buf = usbh_xfer_buf_alloc(host_device, size);
    zassert_not_null(buf);
    std::memcpy(buf->data, data.data(), size);
    buf->len = size;
    host_device->lock();
    int err = usbh_req_setup(host_device, req.bmRequestType, req.bRequest, req.wValue, req.wIndex,
                             req.wLength, buf);
    host_device->unlock();
    usbh_xfer_buf_free(host_device, buf);
    if (err != 0)
    {
        return std::nullopt;
    }
    auto result = host_device->control_in<large_result>(
        {usb::direction::IN, usb::control::request::type::VENDOR,
         usb::control::request::recipient::INTERFACE, VENDOR_READ_LARGE, 0, 0,
         sizeof(large_result)});
    zassert_true(result.exact_size(), "Reading back failed");
    zassert_equal(result->sum, sum, "Received data differs");
    return **result;
}

ZTEST(c2usb_usb_endpoint_virtual, test_control_out_within_control_buffer)
{
    // the data is received into the control buffer, and delivered with the request:
    // a whole number of packets, and a partial last packet
    auto r = write_large(512);
    zassert_true(r.has_value(), "Control OUT of whole packets failed");
    zassert_true(r->guard_ok, "Written past the target");
    r = write_large(500);
    zassert_true(r.has_value(), "Control OUT with a partial last packet failed");
    zassert_true(r->guard_ok, "Written past the target");
}

ZTEST(c2usb_usb_endpoint_virtual, test_control_out_beyond_control_buffer)
{
    // the data stage is received into the control buffer (about 650 bytes from the 1024 byte
    // UDC pool), which is too small, whatever the packets: the request is refused at SETUP,
    // and the function isn't called
    zassert_false(write_large(960).has_value(),
                  "Control OUT of whole packets accepted that the control buffer can't take");
    zassert_false(write_large(1000).has_value(),
                  "Control OUT accepted that the control buffer can't take");
    // the control pipe recovers
    auto r = write_large(100);
    zassert_true(r.has_value(), "Control OUT after the refusal failed");
    zassert_true(r->guard_ok, "Written past the target");
}

ZTEST(c2usb_usb_endpoint_virtual, test_control_in_empty_reply)
{
    // a control read answered with no data has a zero-length data stage, then a status OUT stage
    auto reply = host_device->control_in<uint32_t>(
        {usb::direction::IN, usb::control::request::type::VENDOR,
         usb::control::request::recipient::INTERFACE, VENDOR_READ_EMPTY, 0, 0, sizeof(uint32_t)});
    zassert_not_null(reply.buf, "Control IN with an empty reply failed");
    zassert_equal(reply.as_span().size(), 0, "Unexpected data in the reply");
    // the control pipe is in sync
    sync_usb_thread();
}

static completion_counts read_completions()
{
    auto counts = host_device->control_in<completion_counts>(
        {usb::direction::IN, usb::control::request::type::VENDOR,
         usb::control::request::recipient::INTERFACE, VENDOR_READ_COMPLETIONS, 0, 0,
         sizeof(completion_counts)});
    zassert_true(counts.exact_size(), "Reading the completions failed");
    return **counts;
}

ZTEST(c2usb_usb_endpoint_virtual, test_control_completion)
{
    std::ignore = read_completions();
    constexpr auto type = usb::control::request::type::VENDOR;
    constexpr auto recipient = usb::control::request::recipient::INTERFACE;

    // no data stage
    zassert_true(
        host_device->control_out({usb::direction::OUT, type, recipient, VENDOR_NOTIFY, 0, 0, 0}),
        "No-data request failed");
    // control write
    zassert_true(host_device->control_out(
                     {usb::direction::OUT, type, recipient, VENDOR_NOTIFY, 0, 0, sizeof(uint32_t)},
                     uint32_t(0xcafe)),
                 "Control write failed");
    // control read
    auto value = host_device->control_in<uint32_t>(
        {usb::direction::IN, type, recipient, VENDOR_NOTIFY, 0, 0, sizeof(uint32_t)});
    zassert_true(value.exact_size(), "Control read failed");

    // each completion is delivered before the next request is dispatched
    auto counts = read_completions();
    zassert_equal(counts.completed, 3, "Completions: %u", counts.completed);
    zassert_equal(counts.aborted, 0, "Aborted: %u", counts.aborted);
    zassert_equal(counts.other_request, 0, "Unrequested completions: %u", counts.other_request);

    // a rejected request isn't completed, nor are the requests without registration
    zassert_false(host_device->control_out({usb::direction::OUT, type, recipient, 0x7f, 0, 0, 0}),
                  "Unknown request accepted");
    sync_usb_thread();
    counts = read_completions();
    zassert_equal(counts.completed + counts.aborted + counts.other_request, 0,
                  "Unexpected completions");
}

static void* test_setup()
{
    zassert_equal(usb::test::host::start(), 0, "Failed to start USB host");

    auto& dev = test_device().emplace(usb_mac(), PRODUCT_INFO);
    dev.set_config_for_speed(test_config<usb::speed::FULL>(), usb::speed::FULL);
    if constexpr (usb::df::zephyr::udc_mac::supported_speeds().includes(usb::speed::HIGH))
    {
        dev.set_config_for_speed(test_config<usb::speed::HIGH>(), usb::speed::HIGH);
    }
    dev.open();

    zassert_equal(usb::test::host::bus_resume(), 0, "Failed to issue bus resume");
    zassert_equal(usb::test::host::bus_reset(), 0, "Failed to issue bus reset");
    zassert_equal(usb::test::host::sof_enable(), 0, "Failed to enable SOF generation");
    this_thread::sleep_for(10ms);

    host_device = usb::test::host::wait_for_device();
    zassert_not_null(host_device, "No USB device enumerated on virtual host");
    return nullptr;
}

static void test_before(void*)
{
    // a failed test may have left the device deconfigured
    if (host_configuration() != 1)
    {
        reconfigure();
    }
    // start every test with an idle IN endpoint, a pending receive, and no recorded completion
    test_function().reset();
    // and no halted endpoint
    expect_ok(run_ops({op::UNSTALL_IN, op::UNSTALL_OUT}));
    expect_ok(run_ops({op::CANCEL_IN, op::CANCEL_OUT, op::RECEIVE}));
    k_msgq_purge(&completions);
    // the streams were told of every reconfiguration of the previous test
    k_msgq_purge(&stream_events);
}

static void test_teardown(void*)
{
    test_device()->close();
    test_device().reset();
    zassert_equal(usb::test::host::stop(), 0, "Failed to stop USB host");
}

ZTEST_SUITE(c2usb_usb_endpoint_virtual, nullptr, test_setup, test_before, nullptr, test_teardown);
