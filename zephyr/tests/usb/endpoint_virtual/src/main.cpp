// Tests that every transfer of an endpoint completes exactly once: a cancelled or closed transfer
// reports its cancellation, and never completes a later transfer.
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
#include <span>
#include <initializer_list>
#include <string_view>

#include <usb/df/config_factory.hpp>
#include <usb/df/device.hpp>
#include <usb/df/function.hpp>
#include <usb/df/message.hpp>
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
    SEND,      // send the current text on the IN endpoint
    RECEIVE,   // receive on the OUT endpoint
    CANCEL_IN, // cancel the IN transfer
    CANCEL_OUT // cancel the OUT transfer
};
constexpr size_t MAX_OPS = 4;
using op_results = std::array<int16_t, MAX_OPS>;
constexpr uint8_t VENDOR_RUN_OPS = 1;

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

    void reset()
    {
        caller_thread_ = nullptr;
        resubmit_on_cancel_ = false;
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

    void control_setup_request(usb::df::message& msg,
                               [[maybe_unused]] const usb::df::config::interface& iface) override
    {
        const auto& req = msg.request();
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
};

endpoint_test_function& test_function()
{
    static endpoint_test_function fn;
    return fn;
}

template <usb::speed SPEED>
const auto& test_config()
{
    static const auto config = usb::df::config::make_config(
        usb::df::config::header(usb::df::config::power::bus(100), "ep-test"),
        test_function().config_entry(SPEED));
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

void host_write(std::string_view text)
{
    size_t transferred = 0;
    int err = usb::test::bulk_transfer(
        host_device, uint8_t(BULK_OUT),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()),
        transferred, 1000ms);
    zassert_equal(err, 0, "Bulk OUT transfer failed: %d", err);
    zassert_equal(transferred, text.size(), "Bulk OUT transfer is incomplete");
}

void host_read_expect(std::string_view text)
{
    std::array<uint8_t, 64> data{};
    size_t transferred = 0;
    int err = usb::test::bulk_transfer(host_device, uint8_t(BULK_IN), std::span<uint8_t>(data),
                                       transferred, 1000ms);
    zassert_equal(err, 0, "Bulk IN transfer failed: %d", err);
    zassert_true(std::string_view(reinterpret_cast<const char*>(data.data()), transferred) == text,
                 "Bulk IN received unexpected data");
}

void reconfigure()
{
    zassert_true(host_device->set_configuration(1), "Failed to set configuration");
}

} // namespace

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
    // start every test with an idle IN endpoint, a pending receive, and no recorded completion
    test_function().reset();
    expect_ok(run_ops({op::CANCEL_IN, op::CANCEL_OUT, op::RECEIVE}));
    k_msgq_purge(&completions);
}

static void test_teardown(void*)
{
    test_device()->close();
    test_device().reset();
    zassert_equal(usb::test::host::stop(), 0, "Failed to stop USB host");
}

ZTEST_SUITE(c2usb_usb_endpoint_virtual, nullptr, test_setup, test_before, nullptr, test_teardown);
