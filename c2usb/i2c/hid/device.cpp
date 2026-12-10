// SPDX-License-Identifier: MPL-2.0
#include "i2c/hid/device.hpp"
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include "c2usb.hpp"
#include "hid/application.hpp"
#include "hid/transport.hpp"
#include "i2c/base.hpp"
#include "i2c/hid/standard.hpp"
#include "i2c/slave.hpp"
#include <hid/report.hpp>
#include <magic_enum/magic_enum.hpp>

using namespace ::hid;

static uint16_t get_u16(const uint8_t* data)
{
    return *c2usb::std_layout_cast<const c2usb::le_uint16_t*>(data);
}

namespace i2c::hid
{
device::device(application& app, const product_info& pinfo, const std::span<uint8_t>& buffer,
               i2c::slave& slave, i2c::address address, uint16_t hid_descriptor_reg_address)
    : module(address),
      app_(app),
      pinfo_(pinfo),
      slave_(slave),
      hid_descriptor_reg_(hid_descriptor_reg_address),
      buffer_(buffer)
{
    assert(buffer_.size() >= buffer_size(app_.report_info()));
    slave_.register_module(*this);
}

device::~device()
{
    // deassert int pin
    slave().set_pin_interrupt(false);

    // disable I2C
    slave().unregister_module(*this);

    transport::stop(app_, slot_);
}

void device::link_reset()
{
    // reset application
    transport::stop(app_, slot_);

    // reset puts the device in ON power state
    powered_ = true;

    // TODO: with CONFIG_C2USB_I2C_HID_FULL_COMMAND_SUPPORT the session is only (re)started
    // when the host reads the report descriptor (see process_reply_complete()), so a host
    // that resets the device (e.g. on resume) without re-reading the descriptor loses HID

    // this runs in the I2C ISR, and the application might own the input queue at the moment:
    // in that case leave the queue to it, and flag the reset, so it completes it when releasing
    // (anything but NONE and the ISR's own SENDING: RESETTING is only held within this function)
    auto owner = in_owner_.load();
    while (true)
    {
        if ((owner != in_owner::NONE) and (owner != in_owner::SENDING))
        {
            if (in_owner_.compare_exchange_weak(owner, with_reset_pending(owner)))
            {
                return;
            }
        }
        else if (in_owner_.compare_exchange_weak(owner, in_owner::RESETTING))
        {
            break;
        }
    }
    complete_reset();
}

c2usb::result device::receive_report(session& sess, const std::span<uint8_t>& data,
                                     report::type type)
{
    assert(type != report::type::INPUT);
    if (!slot_.accepts(sess))
    {
        return c2usb::result::connection_reset;
    }
    // the host writes are received into the device's own buffer, the report is only copied
    // into the application's buffer when the transfer completes, so it can be replaced anytime
    slot_.rx_buffers[type] = data;
    return c2usb::result::ok;
}

c2usb::result device::send_report(session& sess, const std::span<const uint8_t>& data)
{
    // while claimed, the queue cannot be consumed by the I2C ISR
    if (auto result = claim_app_input(sess, in_owner::QUEUEING,
                                      c2usb::result::device_or_resource_busy);
        result != c2usb::result::ok)
    {
        return result;
    }
    if (in_queue_.has_value())
    {
        // a single report can be pending, it must be delivered or cancelled first
        return release_app_claim(in_owner::QUEUEING) ? c2usb::result::device_or_resource_busy
                                                      : c2usb::result::connection_reset;
    }
    in_queue_.emplace(data);
    if (not release_app_claim(in_owner::QUEUEING))
    {
        // a host RESET arrived meanwhile, the report is replaced by the reset response
        return c2usb::result::connection_reset;
    }

    // assert the interrupt line only after releasing the queue: if the host reads the input
    // register while it's claimed, it gets an empty report, and the line is deasserted
    slave().set_pin_interrupt(true);
    return c2usb::result::ok;
}

void device::get_hid_descriptor(descriptor& desc) const
{
    // the compile time constant fields are copied at once, instead of byte by byte
    static constexpr auto constant_fields = descriptor().set_registers<registers>();
    desc = constant_fields;
    // fill in the rest with the data from different sources
    desc.set_protocol(app_.report_info());
    desc.set_product_info(pinfo_);
}

void device::send_with_length(const std::span<const uint8_t>& data)
{
    // the length field includes its own size, an empty report is sent as 0 length
    // (the reset response, or the reply to reading without a pending report)
    auto& report_length = *get_buffer<le_uint16_t>();
    report_length =
        static_cast<uint16_t>(data.empty() ? 0 : (REPORT_LENGTH_SIZE + data.size()));

    // send the length 2 bytes, followed by the report data
    slave().send(&report_length, data);
}

bool device::get_report(session& sess, report::selector select)
{
    auto data = sess.get_report(select, buffer_.subspan(REPORT_LENGTH_SIZE));
    if (data.empty())
    {
        return false;
    }
    send_with_length(data);
    return true;
}

inline bool device::get_command(const std::span<const uint8_t>& command_data)
{
    const auto& cmd = *c2usb::std_layout_cast<const command_view*>(command_data.data());
    auto cmd_size = cmd.size();
    uint16_t data_reg = get_u16(command_data.data() + cmd_size);

    if ((command_data.size() != (cmd_size + sizeof(data_reg))) or (data_reg != registers::DATA))
    {
        // invalid size or register
        return false;
    }
    auto* sess = slot_.get();
    if (sess == nullptr)
    {
        // all of these commands are served by the session
        return false;
    }

    switch (cmd.opcode())
    {
    case opcode::GET_REPORT:
    {
        auto type = cmd.report_type();
        if (not magic_enum::enum_contains<report::type>(type))
        {
            return false;
        }
        return get_report(*sess, cmd.report_selector());
    }

#if CONFIG_C2USB_I2C_HID_FULL_COMMAND_SUPPORT
    case opcode::GET_IDLE:
        send_short_data(static_cast<uint16_t>(sess->get_idle(cmd.report_id())));
        return true;

    case opcode::GET_PROTOCOL:
        send_short_data(static_cast<uint16_t>(sess->protocol()));
        return true;
#endif
    default:
        return false;
    }
}

inline void device::send_short_data(uint16_t value)
{
    short_data& data = *get_buffer<short_data>();

    data.length = sizeof(data);
    data.value = value;

    slave().send(&data);
}

inline bool device::reply_request(size_t data_length)
{
    const std::span<const uint8_t> data{buffer_.data(), data_length};
    uint16_t reg = get_u16(data.data());

    if ((data.size() == sizeof(reg)) and (reg == hid_descriptor_reg_address()))
    {
        // HID descriptor tells the host the necessary parameters for communication
        descriptor& desc = *get_buffer<descriptor>();

        get_hid_descriptor(desc);
        slave().send(&desc);
        return true;
    }
    if ((data.size() == sizeof(reg)) and (reg == registers::REPORT_DESCRIPTOR))
    {
        // Report descriptor lets the host interpret the raw report data
        slave().send(app_.report_info().descriptor.to_span());
        return true;
    }
    if ((data.size() > sizeof(reg)) and (reg == registers::COMMAND))
    {
        return get_command(data.subspan(sizeof(reg)));
    }
    // invalid size or register
    return false;
}

void device::complete_reset()
{
    // the caller owns the input queue, and the session is already stopped:
    // replace any pending report with the reset response (0 length input report)
    in_queue_.emplace();
    in_owner_.store(in_owner::NONE);

    // assert the interrupt line only after releasing the queue
    slave().set_pin_interrupt(true);
}

/// @brief  Claims the input queue for the application, on behalf of the session.
/// @param  busy: the result when the queue is owned by the host's read, or a reset
/// @return ok if claimed, otherwise the error to return to the session
c2usb::result device::claim_app_input(const session& sess, in_owner owner, c2usb::result busy)
{
    if (not slot_.accepts(sess))
    {
        return c2usb::result::connection_reset;
    }
    if (not claim_input(owner))
    {
        // the host is reading the queued report, or the device is being reset
        return busy;
    }
    // check again while claimed: a host RESET may have replaced the session since the first check
    if (not slot_.accepts(sess))
    {
        release_app_claim(owner);
        return c2usb::result::connection_reset;
    }
    return c2usb::result::ok;
}

/// @brief  Releases the application's claim on the input queue.
/// @return true if released, false if a host RESET arrived while the queue was claimed:
///         the session is stopped, the queue changes are overwritten, and the reset is completed
bool device::release_app_claim(in_owner owner)
{
    auto current = owner;
    if (in_owner_.compare_exchange_strong(current, in_owner::NONE))
    {
        return true;
    }
    // the reset was deferred to the owner by link_reset()
    assert(current == with_reset_pending(owner));
    complete_reset();
    return false;
}

c2usb::result device::cancel_report_send(session& sess)
{
    // while claimed, the queued report cannot be consumed by the I2C ISR
    if (auto result =
            claim_app_input(sess, in_owner::CANCELLING, c2usb::result::operation_in_progress);
        result != c2usb::result::ok)
    {
        return result;
    }
    if (not in_queue_.has_value() or in_queue_->empty())
    {
        // nothing to cancel (the reset response is not cancellable)
        return release_app_claim(in_owner::CANCELLING) ? c2usb::result::ok
                                                        : c2usb::result::connection_reset;
    }
    auto select = report::selector(report::type::INPUT,
                                   app_.report_info().report_id_present ? in_queue_->front() : 0);
    in_queue_.reset();
    // if the host still reads in response to an already observed interrupt,
    // it gets an empty report, which it ignores
    slave().set_pin_interrupt(false);
    if (not release_app_claim(in_owner::CANCELLING))
    {
        // a host RESET arrived meanwhile, the session is stopped, it gets no callback
        return c2usb::result::connection_reset;
    }

    sess.send_report_callback(select, c2usb::result::operation_canceled);
    return c2usb::result::ok;
}

inline bool device::get_input()
{
    // send the next report from the queue, unless it's being cancelled
    std::span<const uint8_t> input_data{};
    if (claim_input(in_owner::SENDING) and in_queue_.has_value())
    {
        input_data = in_queue_.value();
    }
    if (input_data.empty())
    {
        // this is a reset, or the master is only checking our presence on the bus
        release_input(in_owner::SENDING);
    }
    send_with_length(input_data);

    // de-assert interrupt line now, as if it's only done at stop,
    // the host will try to read another report
    slave().set_pin_interrupt(false);

    return true;
}

bool device::on_start(i2c::direction dir, size_t data_length)
{
    if (stage_ == 0)
    {
        assert(data_length == 0);

        if (dir == i2c::direction::READ)
        {
            // when no register address is sent, the host is reading an input report
            // on the request of the interrupt pin
            return get_input();
        }
        // first part of the transfer, receive register / command
        stage_ = 1;
        slave().receive(buffer_);
        return true;
    }
    // successive start, we must reply to received command
    return (dir == i2c::direction::READ) and reply_request(data_length);
}

inline void device::set_power(bool powered)
{
    if (powered_ != powered)
    {
        powered_ = powered;
        transport::suspend(slot_.get(), not powered);
    }
}

bool device::set_report(report::type type, const std::span<const uint8_t>& data)
{
    // the complete write is in buffer_, data starts with the report length field
    if ((data.size() < REPORT_LENGTH_SIZE) or (get_u16(data.data()) != data.size()))
    {
        // invalid length
        return false;
    }
    auto report_data = data.subspan(REPORT_LENGTH_SIZE);
    auto& target_buffer = slot_.rx_buffers[type];
    auto* sess = slot_.get();
    if ((sess == nullptr) or (report_data.size() > target_buffer.size()))
    {
        // no session, or no (sufficient) buffer was provided by the application for this type
        return false;
    }

    // copy the report into the buffer provided for this report type
    std::ranges::copy(report_data, target_buffer.begin());
    auto report = target_buffer.first(report_data.size());

    // clear the buffer before the callback, so it can set a new buffer
    target_buffer = {};

    // pass it to the app
    sess->set_report(type, report);
    return true;
}

inline bool device::set_command(const std::span<const uint8_t>& command_data)
{
    const auto& cmd = *c2usb::std_layout_cast<const command_view*>(command_data.data());
    auto cmd_size = cmd.size();
    uint16_t data_reg = get_u16(command_data.data() + cmd_size);

    switch (cmd.opcode())
    {
    case opcode::RESET:
    case opcode::SET_POWER:
        if (command_data.size() != cmd_size)
        {
            // invalid size
            return false;
        }
        if (cmd.opcode() == opcode::RESET)
        {
            link_reset();
        }
        else
        {
            set_power(!cmd.sleep());
        }
        return true;

    case opcode::SET_REPORT:
    {
        auto type = cmd.report_type();
        if ((command_data.size() <= (cmd_size + sizeof(data_reg))) or
            (data_reg != registers::DATA) or
            ((type != report::type::FEATURE) and (type != report::type::OUTPUT)))
        {
            // invalid size or register
            return false;
        }

        return set_report(type, command_data.subspan(cmd_size + sizeof(data_reg)));
    }

    default:
        break;
    }

#if CONFIG_C2USB_I2C_HID_FULL_COMMAND_SUPPORT
    const short_data& u16_data = *c2usb::std_layout_cast<const short_data*>(
        command_data.data() + cmd_size + sizeof(data_reg));

    if ((command_data.size() != (cmd_size + sizeof(data_reg) + sizeof(short_data))) or
        (data_reg != registers::DATA) or not u16_data.valid_size())
    {
        // invalid size or register
        return false;
    }

    uint16_t value = u16_data.value;
    switch (cmd.opcode())
    {
    case opcode::SET_IDLE:
        if (slot_.get() != nullptr)
        {
            return slot_.get()->set_idle(cmd.report_id(), value);
        }
        return false;

#if CONFIG_C2USB_I2C_HID_BOOT_MODE
    case opcode::SET_PROTOCOL:
        // SPEC WTF: why isn't the 8-bit protocol value in the command_data.data instead of in the
        // data register?

        if (not magic_enum::enum_contains<protocol>(value))
        {
            return false;
        }
        transport::start(app_, slot_,
                         {.transport = this,
                          .channel = channel::I2C,
                          .boot_protocol = CONFIG_C2USB_I2C_HID_BOOT_MODE});
        return true;
#endif // CONFIG_C2USB_I2C_HID_BOOT_MODE

    default:
        break;
    }
#endif // CONFIG_C2USB_I2C_HID_FULL_COMMAND_SUPPORT
    return false;
}

inline void device::process_write(size_t data_length)
{
    if (data_length < sizeof(uint16_t))
    {
        // too short to contain a register address
        return;
    }
    std::span<uint8_t> data{buffer_.data(), data_length};
    uint16_t reg = get_u16(data.data());
    data = data.subspan(sizeof(reg));

    if (reg == registers::OUTPUT_REPORT)
    {
        // output report received
        set_report(report::type::OUTPUT, data);
    }
    else if (reg == registers::COMMAND)
    {
        // set command received
        set_command(data);
    }
    // else: invalid register
}

void device::process_input_complete(size_t data_length)
{
    // release the queued report, if it was claimed by get_input()
    release_input(in_owner::SENDING);

    // verify sent length
    if (in_queue_.has_value() and ((REPORT_LENGTH_SIZE + in_queue_.value().size()) <= data_length))
    {
        auto input_data = in_queue_.value();
        // input report transmit complete, remove from queue
        in_queue_.reset();

        // if the sent data is a reset response (instead of length, the first 2 bytes are 0)
        if (input_data.empty())
        {
#if !CONFIG_C2USB_I2C_HID_FULL_COMMAND_SUPPORT
            // completed reset, initialize application
            transport::start(
                app_, slot_,
                {.transport = this, .channel = channel::I2C, .boot_protocol = boot::mode::NONE});
#endif
        }
        else if (slot_.get() != nullptr)
        {
            auto selector = report::selector(
                report::type::INPUT, app_.report_info().report_id_present ? input_data.front() : 0);
            slot_.get()->send_report_callback(selector, c2usb::result::ok);
        }
    }
    else if (in_queue_.has_value())
    {
        // assert interrupt line if input reports are pending
        slave().set_pin_interrupt(true);
    }
}

inline void device::process_reply_complete([[maybe_unused]] size_t data_length)
{
#if CONFIG_C2USB_I2C_HID_FULL_COMMAND_SUPPORT
    uint16_t reg = get_u16(buffer_.data());

    if (reg == registers::REPORT_DESCRIPTOR)
    {
        // initialize applications
        transport::start(
            app_, slot_,
            {.transport = this, .channel = channel::I2C, .boot_protocol = boot::mode::NONE});
    }
#endif
}

void device::on_stop(i2c::direction dir, size_t data_length)
{
    // received request from host
    if (dir == i2c::direction::WRITE)
    {
        process_write(data_length);
    }
    else if (stage_ == 0)
    {
        // input register transmit complete
        process_input_complete(data_length);
    }
    else
    {
        // reply transmit complete
        process_reply_complete(data_length);
    }

    // reset I2C restart counter
    stage_ = 0;
}

} // namespace i2c::hid
