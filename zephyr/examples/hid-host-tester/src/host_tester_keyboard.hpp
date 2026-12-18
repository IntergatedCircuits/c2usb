// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <atomic>
#include <cassert>
#include <hid/app/keyboard.hpp>
#include <hid/application.hpp>
#if CONFIG_BT
#include <bluetooth/hid_over_gatt.hpp>
#include <zephyr/bluetooth/conn.h>
#endif

class host_tester_keyboard : public hid::application
{
  public:
    using input_report = hid::app::keyboard::keys_input_report<0>;
    using output_report = hid::app::keyboard::output_report<0>;

    class session : public hid::session
    {
      public:
        session(const hid::session::params& params, uint32_t generation)
            : hid::session(params), generation_(generation)
        {
            receive_report(&leds_buffer_);
        }

        /// @brief  The number of sessions started before this one, which tells apart the sessions
        ///         that reuse the same storage.
        uint32_t generation() const { return generation_; }

        void set_report(hid::report::type type, const std::span<const uint8_t>& data) override
        {
            if ((type == output_report::type()) and (data.size() == sizeof(output_report)))
            {
                auto& report = *reinterpret_cast<const output_report*>(data.data());
                caps_lock_state_ = report.leds.test(hid::page::leds::CAPS_LOCK);
                ++output_report_count_;
                if (auto cb = host_tester_keyboard::instance().out_report_cbk_; cb != nullptr)
                {
                    cb(*this, report);
                }
            }
            receive_report(&leds_buffer_);
        }

        std::span<const uint8_t>
        get_report(hid::report::selector select,
                   [[maybe_unused]] const std::span<uint8_t>& buffer) override
        {
            if (select == input_report::selector())
            {
                return {keys_buffer_.data(), sizeof(keys_buffer_)};
            }
            if (select == output_report::selector())
            {
                return {leds_buffer_.data(), sizeof(leds_buffer_)};
            }
            return {};
        }

        void send_report_callback([[maybe_unused]] hid::report::selector select,
                                  [[maybe_unused]] c2usb::result result) override
        {
            report_pending_ = false;
        }

        bool caps_lock_state() const { return caps_lock_state_; }
        bool has_output_report() const { return output_report_count() != 0; }
        size_t output_report_count() const { return output_report_count_; }

      private:
        friend class host_tester_keyboard;

        const uint32_t generation_;
        alignas(std::uintptr_t) input_report keys_buffer_{};
        alignas(std::uintptr_t) output_report leds_buffer_{};
        std::atomic_bool caps_lock_state_{};
        std::atomic_bool report_pending_{};
        std::atomic_size_t output_report_count_{};
    };

    static host_tester_keyboard& instance()
    {
        static host_tester_keyboard inst;
        return inst;
    }

    void set_report_protocol(const hid::report_protocol& protocol) { report_info_ = protocol; }

    /// @brief  Send the key's new state to the host, unless the previous input report is still
    ///         in flight, as its buffer must stay unchanged until it is delivered.
    /// @return ok, device_or_resource_busy while a report is pending, or the error of
    ///         @ref hid::session::send_report, in which case the key state is unchanged.
    c2usb::result send_key(session& sess, hid::page::keyboard_keypad key, bool pressed)
    {
        if (sess.report_pending_.exchange(true))
        {
            return c2usb::result::device_or_resource_busy;
        }
        sess.keys_buffer_.set_key_state(key, pressed);
        auto result = sess.send_report(&sess.keys_buffer_);
        if (result != c2usb::result::ok)
        {
            sess.keys_buffer_.set_key_state(key, !pressed);
            sess.report_pending_ = false;
        }
        return result;
    }

#if CONFIG_BT
    static constexpr size_t ble_session_count = CONFIG_BT_MAX_CONN;
#else
    static constexpr size_t ble_session_count = 0;
#endif
    static constexpr size_t usb_session_index() { return usb_index; }

    session* session_at(size_t index)
    {
        return ((session_flags_ & (1U << index)) != 0)
                   ? reinterpret_cast<session*>(sessions_[index].data())
                   : nullptr;
    }

    size_t session_index(const session& sess) const
    {
        return std::distance(sessions_.data(), reinterpret_cast<const session_storage_t*>(&sess));
    }

    void set_out_report_callback(void (*cbk)(const session&, const output_report&))
    {
        out_report_cbk_ = cbk;
    }

  private:
    static constexpr size_t usb_index = ble_session_count;
    host_tester_keyboard()
        : hid::application(hid::report_protocol::from_descriptor<
                           hid::app::keyboard::app_report_descriptor<0>()>())
    {}

    hid::session& start(const hid::session::params& params) override
    {
        auto index = usb_index;
#if CONFIG_BT
        if (params.channel == hid::channel::BT_GATT)
        {
            auto& hogp_params =
                static_cast<const bluetooth::hid_over_gatt::session_params&>(params);
            index = bt_conn_index(hogp_params.conn);
            assert(index < usb_index);
        }
        else
#endif
        {
            assert(params.channel == hid::channel::USB);
        }
        auto* session_ptr = std::construct_at(reinterpret_cast<session*>(sessions_[index].data()),
                                              params, session_generation_++);
        session_flags_ |= (1U << index);
        return *session_ptr;
    }

    void stop(hid::session& sess) override
    {
        auto index = std::distance(sessions_.data(), reinterpret_cast<session_storage_t*>(&sess));
        assert(index < int(sessions_.size()));
        session_flags_ &= ~(1U << index);
        std::destroy_at(&sess);
    }

    static_assert(ble_session_count + 1 <= 32);
    std::atomic_uint32_t session_flags_{};
    uint32_t session_generation_{};
    using session_storage_t = std::array<uint8_t, sizeof(session)>;
    alignas(session) std::array<session_storage_t, ble_session_count + 1> sessions_{};
    void (*out_report_cbk_)(const session&, const output_report&){};
};
