// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>
#include <hid/app/keyboard.hpp>
#include <hid/page/power.hpp>
#include <hid/page/simulation.hpp>
#include <hid/report_protocol.hpp>

template <std::uint8_t REPORT_ID>
constexpr auto keys_input_report_descriptor()
{
    return hid::app::keyboard::keys_input_report<REPORT_ID>::descriptor();
}

template <std::uint8_t REPORT_ID>
constexpr auto leds_output_report_descriptor()
{
    return hid::app::keyboard::output_report<REPORT_ID>::descriptor();
}

inline constexpr hid::report::id::type TEST_REPORT_ID = 0;

struct testcase
{
    const char* description;
    hid::report_protocol protocol;
};

inline constexpr auto REPORT_DESCRIPTOR =
    hid::app::keyboard::app_report_descriptor<TEST_REPORT_ID>();

inline constexpr auto TESTCASES = []
{
    using namespace hid::page;
    using namespace hid::rdf;
    using namespace hid::app::keyboard;

    return std::to_array<testcase>({

        // as defined in HID standard 1.11
        {"HID standard report descriptor",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(), // not present when TEST_REPORT_ID == 0
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                usage_page<keyboard_keypad>(),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                logical_limits<1, 1>(0, 1),
                report_size(1),
                report_count(8),
                input::absolute_variable(),
                // reserved byte
                report_count(1),
                report_size(8),
                input::absolute_constant(),
                // LED report
                report_count(5),
                report_size(1),
                usage_page<leds>(),
                usage_limits(leds::NUM_LOCK, leds::KANA),
                logical_limits<1, 1>(0, 1),
                output::absolute_variable(),
                report_count(1),
                report_size(3),
                output::absolute_constant(),
                // key arrays
                report_count(6),
                report_size(8),
                logical_limits<1, 1>(0, keyboard_keypad::KEYBOARD_APPLICATION),
                usage_page<keyboard_keypad>(),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_APPLICATION),
                input::array()
            ) // clang-format on
             )>()},

        // no noteworthy difference, except the order of items
        {"hid-rp default report descriptor",
         hid::report_protocol::from_descriptor<app_report_descriptor<TEST_REPORT_ID>()>()},

        // a separate remark in the standard
        {"An Input item with a data size of zero bytes",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                usage_page<keyboard_keypad>(),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                logical_limits<1, 1>(0, 1),
                report_size(1),
                report_count(8),
                input::absolute_variable(),
                // reserved byte
                report_count(1),
                report_size(8),
                input::absolute_constant(),
                // key arrays
                report_count(6),
                report_size(8),
                logical_limits<1, 1>(0, keyboard_keypad::KEYBOARD_APPLICATION),
                usage_page<keyboard_keypad>(),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_APPLICATION),
                main::data_field_item<0>(main::tag::INPUT, main::field_type::ARRAY), // input::array()

                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},

        // when a usage value is full 32-bits, the usage page is not used
        {"32-bit extended application usage value, no page",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_extended(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),
                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},
        {"32-bit extended application usage value, dummy page",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<simulation>(),
            usage_extended(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),
                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},
        {"32-bit extended data usage value, no page",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            push_globals(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                pop_globals(),
                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_extended_limits(leds::NUM_LOCK, leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"32-bit extended application and data usage values, no page",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_extended(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                report_size(1),
                report_count(8),
                logical_limits<1, 1>(0, 1),
                usage_extended_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                input::absolute_variable(),
                // reserved byte
                input::padding(8),
                // key codes
                report_size(8),
                report_count(6),
                logical_limits<1, 1>(0, keyboard_keypad::KEYPAD_HEXADECIMAL),
                usage_extended_limits(nullusage, keyboard_keypad::KEYPAD_HEXADECIMAL),
                input::array(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_extended_limits(leds::NUM_LOCK, leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"32-bit extended data usage value, dummy page",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<simulation>(),
                usage_extended_limits(leds::NUM_LOCK, leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},

        // usage page is a global item, therefore it is managed in a state table,
        // and applied at the time a main item is encountered in the descriptor
        {"application usage first, usage page after",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage(generic_desktop::KEYBOARD),
            usage_page<generic_desktop>(),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),
                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},
        {"dummy usage page before, actual usage page after application usage",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<simulation>(),
            usage(generic_desktop::KEYBOARD),
            usage_page<generic_desktop>(),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),
                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},
        {"dummy usage page before application usage, actual usage page popped from global item "
         "stack",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            push_globals(),
            usage_page<simulation>(),
            usage(generic_desktop::KEYBOARD),
            pop_globals(),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),
                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},

        // when more data fields are defined than usages, the last usage is applied to the remaining
        // fields
        {"more data fields than usages",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                report_size(1),
                report_count(8),
                logical_limits<1, 1>(0, 1),
                usage_page<keyboard_keypad>(),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                input::absolute_variable(),

                // reserved byte
                input::padding(8),

                // 3 bit flags, each mapped to KEYBOARD_CAPS_LOCK
                // KEYBOARD_CAPS_LOCK = 0x0039,
                // so the first flag will be 1 when it's written as a key code
                report_size(1),
                report_count(3),
                usage(keyboard_keypad::KEYBOARD_CAPS_LOCK),
                input::absolute_variable(),
                input::padding(5),

                // key codes below KEYBOARD_CAPS_LOCK
                report_size(8),
                report_count(5),
                logical_limits<1, 1>(0, keyboard_keypad::KEYBOARD_FORWARDSLASH_QUESTIONMARK),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_FORWARDSLASH_QUESTIONMARK),
                input::array(),

                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},
        {"one usage applies to multiple data fields",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                report_size(1),
                report_count(8),
                logical_limits<1, 1>(0, 1),
                usage_page<keyboard_keypad>(),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                input::absolute_variable(),

                // reserved byte + 1 bit
                input::padding(9),
                // 3 bit flags, each mapped to KEYBOARD_CAPS_LOCK
                // KEYBOARD_CAPS_LOCK = 0x0039,
                // so the third flag will be 1 when it's written as a key code
                report_size(1),
                report_count(3),
                usage(keyboard_keypad::KEYBOARD_CAPS_LOCK),
                input::absolute_variable(),
                input::padding(4),

                // key codes below KEYBOARD_CAPS_LOCK
                report_size(8),
                report_count(5),
                logical_limits<1, 1>(0, keyboard_keypad::KEYBOARD_FORWARDSLASH_QUESTIONMARK),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_FORWARDSLASH_QUESTIONMARK),
                input::array(),

                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},

        // delimiters allow the host to choose between alternative usage interpretations
        {"usage delimiters on non-array data fields",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::NUM_LOCK),
                usage(leds::POWER),
                usage(leds::MUTE),
                usage(leds::SYSTEM_MICROPHONE_MUTE),
                usage(leds::STAND_BY),
                short_item<1>(local::tag::DELIMITER, 0),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::CAPS_LOCK),
                usage_extended(power::TESTED),
                short_item<1>(local::tag::DELIMITER, 0),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},

        // the usage page placement cases above, applied to data fields:
        // the LED usages follow the key codes, whose usage page is still in effect
        {"data usages first, usage page after",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_limits(leds::NUM_LOCK, leds::KANA),
                usage_page<leds>(),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"dummy usage page before, actual usage page after data usages",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<simulation>(),
                usage_limits(leds::NUM_LOCK, leds::KANA),
                usage_page<leds>(),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"dummy usage page before data usages, actual usage page popped from global item stack",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                push_globals(),
                usage_page<simulation>(),
                usage_limits(leds::NUM_LOCK, leds::KANA),
                pop_globals(),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},

        // item data can be stored in more bytes than its value needs
        {"item data stored in more bytes than needed",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            short_item<2>(global::tag::USAGE_PAGE, hid::page::get_info<generic_desktop>().page_id),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                short_item<2>(global::tag::USAGE_PAGE, hid::page::get_info<keyboard_keypad>().page_id),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                logical_limits<4, 4>(0, 1),
                report_size<4>(1),
                report_count<4>(8),
                main::data_field_item<2>(main::tag::INPUT, main::field_type::ABSOLUTE_VARIABLE),
                // reserved byte
                report_count<4>(1),
                report_size<4>(8),
                input::absolute_constant(),
                // LED report
                report_count<4>(5),
                report_size<4>(1),
                short_item<2>(global::tag::USAGE_PAGE, hid::page::get_info<leds>().page_id),
                usage_limits(leds::NUM_LOCK, leds::KANA),
                logical_limits<4, 4>(0, 1),
                main::data_field_item<4>(main::tag::OUTPUT, main::field_type::ABSOLUTE_VARIABLE),
                report_count<4>(1),
                report_size<4>(3),
                output::absolute_constant(),
                // key arrays
                report_count<4>(6),
                report_size<4>(8),
                logical_limits<4, 4>(0, keyboard_keypad::KEYBOARD_APPLICATION),
                short_item<2>(global::tag::USAGE_PAGE, hid::page::get_info<keyboard_keypad>().page_id),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_APPLICATION),
                input::array()
            ) // clang-format on
             )>()},

        // logical limits are signed, so a single byte of 0xDD reads as -35,
        // yet many keyboards in the field encode their key code range this way
        {"(informational) 1-byte Logical Maximum with the top bit set",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                usage_page<keyboard_keypad>(),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                logical_limits<1, 1>(0, 1),
                report_size(1),
                report_count(8),
                input::absolute_variable(),
                // reserved byte
                input::padding(8),
                // key codes
                report_size(8),
                report_count(6),
                logical_min<1>(0),
                short_item<1>(global::tag::LOGICAL_MAXIMUM,
                              static_cast<std::uint8_t>(keyboard_keypad::KEYPAD_HEXADECIMAL)),
                usage_limits(nullusage, keyboard_keypad::KEYPAD_HEXADECIMAL),
                input::array(),

                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},

        // items that don't affect the report data
        {"physical limits and units on data fields",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                physical_limits<1, 1>(0, 1),
                unit::unit<unit::code::CENTIMETER>(),
                unit::exponent(-2),
                // modifier byte
                usage_page<keyboard_keypad>(),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                logical_limits<1, 1>(0, 1),
                report_size(1),
                report_count(8),
                input::absolute_variable(),
                // reserved byte
                input::padding(8),
                // LED report
                report_count(5),
                report_size(1),
                usage_page<leds>(),
                usage_limits(leds::NUM_LOCK, leds::KANA),
                output::absolute_variable(),
                output::padding(3),
                // key arrays
                physical_limits_clear(),
                unit::unit<unit::code::NONE>(),
                unit::exponent(0),
                report_count(6),
                report_size(8),
                logical_limits<1, 1>(0, keyboard_keypad::KEYBOARD_APPLICATION),
                usage_page<keyboard_keypad>(),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_APPLICATION),
                input::array()
            ) // clang-format on
             )>()},
        {"string and designator indices on data fields",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                usage_page<keyboard_keypad>(),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                string_index(1),
                short_item<1>(local::tag::DESIGNATOR_INDEX, 1),
                logical_limits<1, 1>(0, 1),
                report_size(1),
                report_count(8),
                input::absolute_variable(),
                // reserved byte
                input::padding(8),
                // LED report
                report_count(5),
                report_size(1),
                usage_page<leds>(),
                usage_limits(leds::NUM_LOCK, leds::KANA),
                string_index(2),
                short_item<1>(local::tag::DESIGNATOR_INDEX, 2),
                output::absolute_variable(),
                output::padding(3),
                // key arrays
                report_count(6),
                report_size(8),
                logical_limits<1, 1>(0, keyboard_keypad::KEYBOARD_APPLICATION),
                usage_page<keyboard_keypad>(),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_APPLICATION),
                string_index(3),
                input::array()
            ) // clang-format on
             )>()},

        // array values map to usages relative to Logical Minimum and Usage Minimum,
        // here a value of 0 is out of range, meaning no key is pressed
        {"key code array with Logical Minimum and Usage Minimum of 1",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                usage_page<keyboard_keypad>(),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                logical_limits<1, 1>(0, 1),
                report_size(1),
                report_count(8),
                input::absolute_variable(),
                // reserved byte
                input::padding(8),
                // key codes
                report_size(8),
                report_count(6),
                logical_limits<1, 1>(1, keyboard_keypad::KEYBOARD_APPLICATION),
                usage_limits(keyboard_keypad::ERROR_ROLLOVER, keyboard_keypad::KEYBOARD_APPLICATION),
                input::array(),

                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},

        // the same report layout, split into data fields differently
        {"modifiers as separate data items",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                usage_page<keyboard_keypad>(),
                logical_limits<1, 1>(0, 1),
                report_size(1),
                report_count(1),
                usage(keyboard_keypad::KEYBOARD_LEFT_CONTROL),
                input::absolute_variable(),
                usage(keyboard_keypad::KEYBOARD_LEFT_SHIFT),
                input::absolute_variable(),
                usage(keyboard_keypad::KEYBOARD_LEFT_ALT),
                input::absolute_variable(),
                usage(keyboard_keypad::KEYBOARD_LEFT_GUI),
                input::absolute_variable(),
                usage(keyboard_keypad::KEYBOARD_RIGHT_CONTROL),
                input::absolute_variable(),
                usage(keyboard_keypad::KEYBOARD_RIGHT_SHIFT),
                input::absolute_variable(),
                usage(keyboard_keypad::KEYBOARD_RIGHT_ALT),
                input::absolute_variable(),
                usage(keyboard_keypad::KEYBOARD_RIGHT_GUI),
                input::absolute_variable(),
                // reserved byte
                input::padding(8),
                // key codes
                report_size(8),
                report_count(6),
                logical_limits<1, 1>(0, keyboard_keypad::KEYBOARD_APPLICATION),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_APPLICATION),
                input::array(),

                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},
        {"key codes as two arrays",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                // modifier byte
                usage_page<keyboard_keypad>(),
                usage_limits(keyboard_keypad::KEYBOARD_LEFT_CONTROL, keyboard_keypad::KEYBOARD_RIGHT_GUI),
                logical_limits<1, 1>(0, 1),
                report_size(1),
                report_count(8),
                input::absolute_variable(),
                // reserved byte
                input::padding(8),
                // key codes, 3 + 3
                report_size(8),
                report_count(3),
                logical_limits<1, 1>(0, keyboard_keypad::KEYBOARD_APPLICATION),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_APPLICATION),
                input::array(),
                usage_limits(nullusage, keyboard_keypad::KEYBOARD_APPLICATION),
                input::array(),

                leds_output_report_descriptor<TEST_REPORT_ID>()
            ) // clang-format on
             )>()},
        {"LED usages as a list",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            conditional_report_id<TEST_REPORT_ID>(),
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                usage(leds::NUM_LOCK),
                usage(leds::CAPS_LOCK),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},

        // variants of testcase 14, each changing one property of its delimited sets,
        // to tell how a host interprets them, from the LED bit it uses for Caps Lock:
        // - as the specification requires, a delimited set is one usage of one control:
        //   Caps Lock stays in bit 1
        // - ignoring the delimiters, each usage of a set takes a bit of its own:
        //   a set before Caps Lock moves it to a higher bit
        // - as Linux does, the usages of the first set take a bit each,
        //   and every usage from the second set's start on is dropped
        {"delimited set of two LED usages on the Caps Lock bit",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                usage(leds::NUM_LOCK),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::CAPS_LOCK),
                usage(leds::MUTE),
                short_item<1>(local::tag::DELIMITER, 0),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"delimited set of two LED usages before the Caps Lock bit",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::NUM_LOCK),
                usage(leds::MUTE),
                short_item<1>(local::tag::DELIMITER, 0),
                usage(leds::CAPS_LOCK),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"two delimited sets of two LED usages, the second on the Caps Lock bit",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::NUM_LOCK),
                usage(leds::MUTE),
                short_item<1>(local::tag::DELIMITER, 0),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::CAPS_LOCK),
                usage(leds::STAND_BY),
                short_item<1>(local::tag::DELIMITER, 0),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"delimited set of five LED usages on the Caps Lock bit",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                usage(leds::NUM_LOCK),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::CAPS_LOCK),
                usage(leds::POWER),
                usage(leds::MUTE),
                usage(leds::SYSTEM_MICROPHONE_MUTE),
                usage(leds::STAND_BY),
                short_item<1>(local::tag::DELIMITER, 0),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"delimited set on the Caps Lock bit, with a 32-bit extended alternative of another page",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                usage(leds::NUM_LOCK),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::CAPS_LOCK),
                usage_extended(power::TESTED),
                short_item<1>(local::tag::DELIMITER, 0),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        // a host only passes this if it supports alternative usages, which is optional;
        // the Caps Lock bit is a field of its own, so that a host ignoring the delimiters
        // can't shift the usages
        {"(informational) delimited set with Caps Lock as the alternative usage",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(1),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                usage(leds::NUM_LOCK),
                output::absolute_variable(),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::MUTE),
                usage(leds::CAPS_LOCK),
                short_item<1>(local::tag::DELIMITER, 0),
                output::absolute_variable(),
                report_count(3),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        // tell apart whether a set misplaces the usages after it, before it, or all of the field,
        // and whether the Delimiter items alone have an effect
        {"delimited set of two LED usages after the Caps Lock bit",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                usage(leds::NUM_LOCK),
                usage(leds::CAPS_LOCK),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::SCROLL_LOCK),
                usage(leds::MUTE),
                short_item<1>(local::tag::DELIMITER, 0),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"delimited set of two LED usages in a data field after the Caps Lock bit's field",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(2),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                usage(leds::NUM_LOCK),
                usage(leds::CAPS_LOCK),
                output::absolute_variable(),
                report_count(3),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::SCROLL_LOCK),
                usage(leds::MUTE),
                short_item<1>(local::tag::DELIMITER, 0),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"delimited set of two LED usages in a data field before the Caps Lock bit's field",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(1),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::NUM_LOCK),
                usage(leds::MUTE),
                short_item<1>(local::tag::DELIMITER, 0),
                output::absolute_variable(),
                report_count(4),
                usage(leds::CAPS_LOCK),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},
        {"delimited set of a single LED usage on the Caps Lock bit",
         hid::report_protocol::from_descriptor<descriptor( // clang-format off
            usage_page<generic_desktop>(),
            usage(generic_desktop::KEYBOARD),
            collection::application(
                keys_input_report_descriptor<TEST_REPORT_ID>(),

                report_size(1),
                report_count(5),
                logical_limits<1, 1>(0, 1),
                usage_page<leds>(),
                usage(leds::NUM_LOCK),
                short_item<1>(local::tag::DELIMITER, 1),
                usage(leds::CAPS_LOCK),
                short_item<1>(local::tag::DELIMITER, 0),
                usage(leds::SCROLL_LOCK),
                usage(leds::COMPOSE),
                usage(leds::KANA),
                output::absolute_variable(),
                output::padding(3)
            ) // clang-format on
             )>()},

        // TODO: data fields inside nested logical and physical collections,
        //       the LEDs in a separate logical collection, and an empty nested collection
        // TODO: a key code array with its usages given as two Usage Minimum/Maximum pairs,
        //       which the host has to join into a single usage list (HID 1.11, 6.2.2.8)
        // TODO: long items, which have no defined tags, so the host must skip them;
        //       blocked by the hid-rp parser, which rejects long items (ex_item_long)
        // TODO: main item flags that don't affect the report data, such as Non Volatile
        //       on the LED output, Null State and No Preferred on the key code array
    });
}();

inline constexpr std::size_t TESTCASE_COUNT = TESTCASES.size();

constexpr const auto& testcases()
{
    return TESTCASES;
}

consteval bool report_table_matches(std::size_t index)
{
    constexpr auto reference = hid::make_report_properties_table<REPORT_DESCRIPTOR>();
    const hid::report_protocol::parser<> parser{TESTCASES[index].protocol.descriptor};
    if (parser.report_count() != reference.size())
    {
        return false;
    }
    std::array<hid::report::properties, reference.size()> table{};
    parser.fill_report_properties_table(table);
    return std::ranges::equal(table, reference,
                              [](const hid::report::properties& a, const hid::report::properties& b)
                              { return (a.selector == b.selector) and (a.size == b.size); });
}

/// @brief  Check each testcase in a separate constant evaluation, to stay within the compiler's
///         constexpr operation limit, and to name the failing testcase index in the diagnostic.
template <std::size_t INDEX>
struct report_table_check
{
    static_assert(report_table_matches(INDEX),
                  "every testcase must define the reports of REPORT_DESCRIPTOR");
    static constexpr bool value = true;
};

static_assert(
    []<std::size_t... INDEX>(std::index_sequence<INDEX...>)
    {
        return (report_table_check<INDEX>::value and ...);
    }(std::make_index_sequence<TESTCASE_COUNT>{}));
