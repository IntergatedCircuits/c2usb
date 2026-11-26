// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cassert>
#include <cstdint>
#include <span>
#include "hid/application.hpp"

namespace hid
{
/// @brief  Interface for different transport layers.
///         The session calls ( @ref send_report, @ref receive_report, @ref cancel_report_send)
///         may come from any context, and from sessions that are already stopped: those calls
///         must be rejected with connection_reset. @ref start, @ref stop and the session callbacks
///         are invoked from the transport's own event context, see @ref hid::application.
class transport : public c2usb::interface
{
  public:
    /// @brief  Helper class to manage FEATURE and OUTPUT buffers.
    class reports_receiver
    {
      public:
        constexpr reports_receiver() = default;

        constexpr std::span<uint8_t>& operator[](report::type type)
        {
            return buffers_[static_cast<uint8_t>(type) - OFFSET];
        }
        constexpr const std::span<uint8_t>& operator[](report::type type) const
        {
            return buffers_[static_cast<uint8_t>(type) - OFFSET];
        }
        [[nodiscard]] constexpr std::span<uint8_t>& largest()
        {
            return (buffers_[0].size() > buffers_[1].size()) ? buffers_[0] : buffers_[1];
        }

      private:
        constexpr static auto OFFSET =
            static_cast<uint8_t>(std::min(report::type::FEATURE, report::type::OUTPUT));
        static_assert((static_cast<uint8_t>(std::max(report::type::FEATURE, report::type::OUTPUT)) -
                       OFFSET) == 1);

        std::array<std::span<uint8_t>, 2> buffers_{};
    };

    virtual c2usb::result send_report(session& sess, const std::span<const uint8_t>& data) = 0;
    virtual c2usb::result receive_report(session& sess, const std::span<uint8_t>& data,
                                         report::type type = report::type::OUTPUT) = 0;
    /// @brief  Withdraw the pending INPUT report, see @ref session::cancel_report_send.
    virtual c2usb::result cancel_report_send([[maybe_unused]] session& sess)
    {
        return std::errc::operation_not_supported;
    }

  protected:
    /// @brief  The session of a single host connection, together with its receive buffers.
    ///         The session is only changed through @ref start and @ref stop.
    class session_slot
    {
      public:
        reports_receiver rx_buffers; // NOLINT(*-non-private-member-variables-in-classes)

        /// @brief  The current session, nullptr while there's none, or while it's being started.
        [[nodiscard]] session* get() const
        {
            // NOLINTNEXTLINE(*-reinterpret-cast, performance-no-int-to-ptr)
            return reinterpret_cast<session*>(reinterpret_cast<std::uintptr_t>(sess_) & ~STARTING);
        }

        /// @brief  Checks whether the calling session is the current one,
        ///         or the one being started (which may call the transport from its constructor).
        [[nodiscard]] bool accepts(const session& s) const
        {
            // a stopped session is detached before the next one is started,
            // so it's told apart from the one being started
            // NOLINTNEXTLINE(*-reinterpret-cast)
            return (sess_ == &s) or ((reinterpret_cast<std::uintptr_t>(sess_) == STARTING) and
                                     (s.tp_.load() != nullptr));
        }

      private:
        friend class transport; // start() and stop() are the only writers

        // tag value of sess_ while app.start() runs, never a valid session address
        static constexpr std::uintptr_t STARTING = 1;
        static_assert(alignof(session) > STARTING);

        session* sess_{};
    };

    /// @brief  Starts a session with the given parameters, or replaces the current one
    ///         if its boot protocol differs.
    // NOLINTNEXTLINE(readability-convert-member-functions-to-static)
    void start(application& app, session_slot& slot, const session::params& params)
    {
        assert(params.transport == this);
        if (auto* sess = slot.get(); sess != nullptr)
        {
            if (sess->boot_protocol() == params.boot_protocol)
            {
                return;
            }
            stop(app, slot);
        }
        slot.rx_buffers = {};
        // NOLINTNEXTLINE(*-reinterpret-cast, performance-no-int-to-ptr)
        slot.sess_ = reinterpret_cast<session*>(session_slot::STARTING);
        slot.sess_ = &app.start(params);
    }
    /// @brief  Update the session's suspend state, and notify it if changed.
    static void suspend(session* sess, bool suspended)
    {
        if ((sess != nullptr) and (sess->suspended_ != suspended))
        {
            sess->suspended_ = suspended;
            sess->suspend_callback(suspended);
        }
    }

    /// @brief  Stops the current session: detaches it from the transport, so it can't reach it
    ///         anymore, and drops the receive buffers it provided.
    static void stop(application& app, session_slot& slot)
    {
        auto* sess = slot.get();
        slot.sess_ = nullptr;
        if (sess != nullptr)
        {
            sess->tp_.store(nullptr);
            app.stop(*sess);
        }
        slot.rx_buffers = {};
    }
};

} // namespace hid
