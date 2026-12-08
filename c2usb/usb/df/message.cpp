// SPDX-License-Identifier: MPL-2.0
#include "usb/df/message.hpp"
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include "raw_to_hex_string.hpp"
#include "usb/base.hpp"
#include "usb/control.hpp"
#include "usb/df/transfer.hpp"
#include "usb/standard/descriptors.hpp"
#include <string_view>

namespace usb::df
{
uint8_t* buffer::allocate(size_type size)
{
    // need to increase CONTROL_BUFFER_SIZE
    assert(data_ and ((used_length() + size) <= max_size()));
    auto* ptr = data_ + used_length();
    used_length_ += size;
    return ptr;
}

void buffer::free(size_type size)
{
    assert(size <= used_length_);
    used_length_ -= size;
}

void string_message::set_pending(buffer::size_type received)
{
    // a control write's data is received in the buffer, keep it accounted for
    buffer_.used_length_ = received;
    target_ = nullptr;
    data_ = transfer::stall();
#ifndef NDEBUG
    replied_ = false;
#endif
}

void string_message::set_reply(const transfer& t)
{
    assert(not replied_ and "the request is already replied to");
#ifndef NDEBUG
    replied_ = true;
#endif
    if (request().direction() == direction::IN)
    {
        data_ = transfer(t.data(), std::min(transfer::size_type(request().wLength), t.size()));
    }
    else
    {
        // only the acceptance is a reply, the received data stays readable
        assert(t.empty());
        data_ = transfer();
    }
}

void string_message::reject()
{
    assert(not replied_ and "the request is already replied to");
#ifndef NDEBUG
    replied_ = true;
#endif
    target_ = nullptr;
    data_ = transfer::stall();
}

void string_message::send_buffer()
{
    if (request().direction() != direction::IN) [[unlikely]]
    {
        assert(false);
        return reject();
    }
    set_reply(buffer_);
}

usb::standard::descriptor::string* string_message::safe_allocate(size_t& size, size_t char_ratio)
{
    // convert the ratio to byte size
    char_ratio *= sizeof(char16_t);
    // bLength is a single byte, so the descriptor cannot exceed 255 bytes
    constexpr size_t max_descriptor_size = std::numeric_limits<uint8_t>::max();
    auto max_size = (std::min<size_t>(buffer_.max_size(), max_descriptor_size) -
                     sizeof(usb::standard::descriptor::string)) /
                    char_ratio;
    if (size > max_size)
    {
        // either the string is too long for bLength, or CONTROL_BUFFER_SIZE needs to be increased
        assert(false);
        size = max_size;
    }
    auto* buf = buffer_.allocate(sizeof(usb::standard::descriptor::string) + (size * char_ratio));
    return new (buf) usb::standard::descriptor::string(buffer_.used_length());
}

template <>
void string_message::send_string(const char* str)
{
    return send_string(std::string_view(str));
}

template <>
void string_message::send_string(const char16_t* str)
{
    return send_string(std::u16string_view(str));
}

void string_message::send_as_hex_string(std::span<const uint8_t> data)
{
    auto trimmed_size = data.size();
    auto* string_desc = safe_allocate(trimmed_size, 2);
    raw_to_hex_string(data, std::span(string_desc->Data, trimmed_size * 2));
    return send_buffer();
}

void message::confirm()
{
    string_message::set_reply(transfer());
}

void message::set_reply(bool accept)
{
    if (accept)
    {
        confirm();
    }
    else
    {
        reject();
    }
}

void message::send_data(const std::span<const uint8_t>& data)
{
    if (request().direction() != direction::IN) [[unlikely]]
    {
        assert(false);
        return reject();
    }
    string_message::set_reply(data);
}

} // namespace usb::df
