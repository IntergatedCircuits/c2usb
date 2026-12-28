// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cassert>
#include <cstring>
#include <new>
#include <string_view>

#include "c2usb.hpp"
#include "sized_unsigned.hpp"
#include "usb/control.hpp"
#include "usb/df/transfer.hpp"

namespace usb::standard::descriptor
{
struct string;
}

namespace usb::df
{
class mac;
class message;
class string_message;

/// @brief  The message_target is told how a control transfer it accepted has ended.
///         A request handler registers one with @ref message::notify_completion().
class message_target : public interface
{
  protected:
    /// @brief  Called exactly once for each control transfer this target was registered for,
    ///         in the USB dispatch context, before the next request or bus event is processed.
    ///         Ignores them by default, so only the targets that register need to override it.
    /// @param  msg: the transfer's message: its request() is valid, its data() is not
    /// @param  success: true if the device has finished its side of the transfer: the status
    ///         stage completed, or, where the controller doesn't report it, the data IN stage.
    ///         This doesn't guarantee the host's acknowledgement, as some controllers report
    ///         the status stage when it is started.
    ///         false if the transfer ended otherwise: a new SETUP, bus reset, detach or power
    ///         loss came first. The host may or may not have seen it complete.
    virtual void control_complete([[maybe_unused]] const message& msg,
                                  [[maybe_unused]] bool success)
    {}

    constexpr message_target() = default;

  private:
    friend class mac; // the MAC delivers the completion
};

/// @brief  The buffer allows incremental, distributed construction of control messages.
class buffer
{
  public:
    using size_type = uint16_t;

    [[nodiscard]] size_type max_size() const { return size_; }
    [[nodiscard]] size_type used_length() const { return used_length_; }
    [[nodiscard]] bool empty() const { return used_length() == 0; }
    [[nodiscard]] uint8_t* begin() const { return data_; }
    [[nodiscard]] uint8_t* end() const { return data_ + used_length(); }

    void clear() { used_length_ = 0; }
    [[nodiscard, gnu::returns_nonnull]] uint8_t* allocate(size_type size);
    void free(size_type size);

    template <typename T, typename... Args>
    [[nodiscard]] T* allocate(Args&&... args)
    {
        return new (allocate(sizeof(T))) T(std::forward<Args>(args)...);
    }

    template <typename T>
    void append(const T& data)
        requires(std::is_trivially_copyable_v<T>)
    {
        std::memcpy(allocate(sizeof(data)), &data, sizeof(data));
    }

    constexpr buffer() = default;
    buffer(const buffer&) = delete;
    buffer& operator=(const buffer&) = delete;
    buffer(buffer&&) = delete;
    buffer& operator=(buffer&&) = delete;
    ~buffer() = default;

  private:
    friend class mac;
    friend class string_message;
    constexpr void assign(uint8_t* data, size_type size)
    {
        data_ = data;
        size_ = size;
        used_length_ = 0;
    }

    uint8_t* data_{};
    size_type size_{};
    size_type used_length_{};
};

/// @brief  The string_message class provides interface to reply string (descriptor) messages
/// to the USB host.
class string_message
{
  public:
    [[nodiscard]] const auto& request() const { return request_; }
    [[nodiscard]] istring index() const { return request().wValue.low_byte(); }
    [[nodiscard]] uint16_t language_id() const { return request().wIndex; }

    void reject();

    template <typename T>
    void send_string(const std::basic_string_view<T>& str)
        requires(std::is_same_v<T, char> or std::is_same_v<T, char16_t>)
    {
        auto trimmed_size = str.size();
        auto* string_desc = safe_allocate(trimmed_size);
        std::copy(str.begin(), str.begin() + trimmed_size, string_desc->Data);
        return send_buffer();
    }
    template <typename T>
    void send_string(const T* str);

    void send_as_hex_string(std::span<const uint8_t> data);

  protected:
    constexpr string_message() = default;

    void set_reply(const transfer& t);
    void send_buffer();

    /// @brief  Starts dispatching the request. Until the handler replies, the reply is a STALL,
    ///         so a request without a reply is rejected.
    /// @param  received: the size of a control write's data, received into the buffer
    void set_pending(buffer::size_type received = 0);

    // NOLINTBEGIN(*-non-private-member-variables-in-classes)
    C2USB_USB_TRANSFER_ALIGN(control::request, request_) {};
    df::buffer buffer_;
    // the reply: the data to send, empty to accept, or STALL
    transfer data_;
    message_target* target_{};
#ifndef NDEBUG
    // only to detect handlers that reply more than once, or not at all
    bool replied_{};
#endif
    // NOLINTEND(*-non-private-member-variables-in-classes)

  private:
    standard::descriptor::string* safe_allocate(size_t& size, size_t char_ratio = 1);
};

/// @brief  The message class provides interface to exchange control messages with the USB host.
class message : protected string_message
{
  public:
    using string_message::string_message;
    string_message& to_string_message() { return *(this); }

    using string_message::request;

    /// @brief  The data stage of a control write (OUT request with wLength > 0), received in
    ///         the control buffer: at most wLength bytes. Valid until the reply.
    ///         Empty for other requests.
    ///         The control buffer limits the size of control writes, see
    ///         @ref mac::set_control_buffer().
    [[nodiscard]] std::span<const uint8_t> data() const
    {
        if (request().direction() != direction::OUT)
        {
            return {};
        }
        return {buffer_.begin(), buffer_.used_length()};
    }
    /// @brief  The control buffer: builds the reply to an IN request.
    ///         For a control write it holds the received data(), don't modify it.
    df::buffer& buffer() { return buffer_; }

    using string_message::reject;
    void confirm();
    void set_reply(bool accept);

    template <typename T>
    void send_value(T value) // NOLINT(performance-unnecessary-value-param)
        requires(std::is_convertible_v<T, sized_unsigned_t<sizeof(T)>>)
    {
        using integral_type = sized_unsigned_t<sizeof(T)>;
        assert(buffer().empty() and (request().direction() == direction::IN));
        buffer().append(bitfilled::packed_integer<std::endian::little, sizeof(T)>(
            static_cast<integral_type>(value)));
        send_buffer();
    }

    template <typename T>
    void send_value(T value)
        requires(std::is_enum_v<T>)
    {
        send_value(static_cast<std::underlying_type_t<T>>(value));
    }

    /// @brief  Replies with data that isn't in the control buffer. It's sent from where it is,
    ///         after the request handler returns: it must stay valid, and be in memory that the USB
    ///         driver can send from. Prefer to `append()` small data to the @ref buffer(), and
    ///         @ref send_buffer().
    void send_data(const std::span<const uint8_t>& data);

    /// @brief  The same as @ref send_data(), with an object.
    template <typename T>
    void send(const T& data)
    {
        send_data(std::span<const uint8_t>(std_layout_cast<const uint8_t*>(&data), sizeof(data)));
    }
    // a temporary is gone by the time it's sent
    template <typename T>
    void send(const T&& data) = delete;

    using string_message::send_buffer;

    /// @brief  Requests that the target is told how this transfer ends, see
    ///         @ref message_target::control_complete(). Call it while handling the request,
    ///         before or after the reply. Only one target can be registered per transfer.
    ///         Has no effect if the request is rejected.
    void notify_completion(message_target& target)
    {
        assert((target_ == nullptr) or (target_ == &target));
        target_ = &target;
    }
};

} // namespace usb::df
