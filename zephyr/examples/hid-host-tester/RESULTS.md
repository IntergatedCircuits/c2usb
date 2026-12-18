# HID host tester results

Results of the [HID host tester](README.md) over USB, on Windows, macOS, Android and Linux.
See the README for how the tests run, and for the [testcase list](README.md#testcases).

## Setup

| | |
|---|---|
| Tester | nRF52840 DK, USB only variant (`prj.conf`) |
| SDK | nRF Connect SDK v3.4.3 (nRF52840 DK), Zephyr v4.5.1 (Linux tester), both with the c2usb [Zephyr driver patches](README.md#zephyr-driver-patches) |
| Windows host | Windows 11 (`10.0.26100.9711`) |
| macOS host | macOS Tahoe 26.7.1 |
| Android host | Android 8.0, Linux kernel 3.18.66 |
| Linux host | Linux kernel 6.18.58.1 (WSL 2, `6.18.58.1-microsoft-standard-WSL2`) |
| Linux tester | `native_sim`, USB/IP variant (`prj.conf` + `usbip.conf`), attached over USB/IP (see [Linux](#linux)) |

## Summary

| # | Testcase | Windows | macOS | Android | Linux 6.18 |
|---|----------|---------|-------|---------|------------|
| 1 | HID standard report descriptor | ✅ | ✅ | ✅ | ✅ |
| 2 | hid-rp default report descriptor | ✅ | ✅ | ✅ | ✅ |
| 3 | An Input item with a data size of zero bytes | ❌ rejected | ✅ | ✅ | ✅ |
| 4 | 32-bit extended application usage value, no page | ✅ | ❌ | ✅ | ✅ |
| 5 | 32-bit extended application usage value, dummy page | ✅ | ❌ | ✅ | ✅ |
| 6 | 32-bit extended data usage value, no page | ❌ rejected | ✅ | ✅ | ✅ |
| 7 | 32-bit extended application and data usage values, no page | ✅ | ❌ | ✅ | ✅ |
| 8 | 32-bit extended data usage value, dummy page | ✅ | ✅ | ✅ | ✅ |
| 9 | application usage first, usage page after | ✅ | ✅ | ❌ | ✅ |
| 10 | dummy usage page before, actual usage page after application usage | ✅ | ✅ | ❌ | ✅ |
| 11 | dummy usage page before application usage, actual usage page popped from global item stack | ✅ | ✅ | ❌ | ✅ |
| 12 | more data fields than usages | ✅ | ✅ | ✅ | ✅ |
| 13 | one usage applies to multiple data fields | ✅ | ❌ | ✅ | ✅ |
| 14 | usage delimiters on non-array data fields | ❌ | ❌ | ❌ | ❌ |
| 15 | data usages first, usage page after | ✅ | ❌ | ❌ | ✅ |
| 16 | dummy usage page before, actual usage page after data usages | ✅ | ❌ | ❌ | ✅ |
| 17 | dummy usage page before data usages, actual usage page popped from global item stack | ✅ | ❌ | ❌ | ✅ |
| 18 | item data stored in more bytes than needed | ❌ rejected | ✅ | ✅ | ✅ |
| 19 | (informational) 1-byte Logical Maximum with the top bit set | ✅ | ✅ | ✅ | ✅ |
| 20 | physical limits and units on data fields | ✅ | ✅ | ✅ | ✅ |
| 21 | string and designator indices on data fields | ✅ | ✅ | ✅ | ✅ |
| 22 | key code array with Logical Minimum and Usage Minimum of 1 | ✅ | ✅ | ✅ | ✅ |
| 23 | modifiers as separate data items | ✅ | ✅ | ✅ | ✅ |
| 24 | key codes as two arrays | ✅ | ✅ | ✅ | ✅ |
| 25 | LED usages as a list | ✅ | ✅ | ✅ | ✅ |
| 26 | delimited set of two LED usages on the Caps Lock bit | ❌ | ✅ | ✅ | ✅ |
| 27 | delimited set of two LED usages before the Caps Lock bit | ❌ | ❌ | ❌ | ❌ |
| 28 | two delimited sets of two LED usages, the second on the Caps Lock bit | ❌ | ❌ | ❌ | ❌ |
| 29 | delimited set of five LED usages on the Caps Lock bit | ❌ | ✅ | ✅ | ✅ |
| 30 | delimited set on the Caps Lock bit, with a 32-bit extended alternative of another page | ❌ | ✅ | ✅ | ✅ |
| 31 | (informational) delimited set with Caps Lock as the alternative usage | ❌ | ❌ | ❌ | ❌ |
| 32 | delimited set of two LED usages after the Caps Lock bit | ❌ | ✅ | ✅ | ✅ |
| 33 | delimited set of two LED usages in a data field after the Caps Lock bit's field | ❌ | ✅ | ✅ | ✅ |
| 34 | delimited set of two LED usages in a data field before the Caps Lock bit's field | ✅ | ❌ | ✅ | ✅ |
| 35 | delimited set of a single LED usage on the Caps Lock bit | ❌ | ✅ | ✅ | ✅ |
| | **Passed** | **22/35** | **23/35** | **25/35** | **31/35** |

"Rejected" marks a descriptor the host didn't use at all:
it sent no LED report, and didn't read the input endpoint.

Testcases 26–35 vary the delimiters of testcase 14, to find out how each host interprets them
(see [Delimiters](#delimiters-testcase-14-and-2635)).

The delimiter testcases 14, 27, 28 and 31 fail on all four hosts, and 15–17 fail on both macOS
and Android. Otherwise each host fails different testcases:
a descriptor working on one of them says little about the others.
Linux 6.18 passes every other testcase, also 9–11 and 15–17, which fail on Android's Linux 3.18:
the HID parser changed in between (see [Android](#usage-page-after-application-usage-9-10-11)).

## Delimiters (testcase 14 and 26–35)

Testcase 14 fails on every host, so it is worth checking that the descriptor itself is valid.
The HID 1.11 specification describes delimiters in section 6.2.2.8 (page 42):

> Two or more alternative usages may be associated with a control by simply bracketing them
> with Delimiter items. [...] The usages that form a delimited set are organized in order of
> preference, where the first usage declared is the most preferred usage for the control.
> HID parsers must handle Delimiters however, the support for the alternative usages that
> they define is optional. [...]
> Delimiters cannot be used when defining usages that apply to Application Collections or
> Array items.

So a delimited set describes a single control, and a host must at least apply the first usage
of each set to it. Testcase 14 uses delimiters on the LED output field, a variable field,
neither an array nor an application collection:

| Bit | Usages | The control's preferred usage |
|-----|--------|-------------------------------|
| 0 | delimited set: Num Lock, Power, Mute, System Microphone Mute, Stand-by | Num Lock |
| 1 | delimited set: Caps Lock, Tested (Power page, 32-bit extended usage) | Caps Lock |
| 2–4 | Scroll Lock, Compose, Kana | |
| 5–7 | padding | |

A host that only supports the required minimum, the first usage of each set,
finds Caps Lock in bit 1, and passes. hid-rp's descriptor checks accept the descriptor too:
the delimiters aren't nested, contain only usages, and aren't used on an array.
The testcase is valid, and the hosts fail it differently:

- **macOS** reports Caps Lock in bit 5, which is padding: it ignores the delimiters,
  and assigns the 10 usages to the bits one by one. Caps Lock, the 6th usage,
  lands past the end of the field (see [macOS](#delimiters-14-2635-1)).
- **Android** (Linux 3.18) doesn't map the Caps Lock LED. This is consistent with the Linux
  HID parser applying the first set's usages to separate bits, and dropping all usages after
  the second set's start (see [Android](#delimiters-14)).
- **Linux 6.18** confirms this: its input device for the descriptor has the Num Lock, Mute
  and Sleep LEDs, for the usages of the first set, and no Caps Lock LED
  (see [Linux](#delimiters-14-1)).
- **Windows** sends LED reports with Caps Lock off, but none with Caps Lock on.
  The variants below show that it puts the usages of a field with a delimited set one bit
  lower per set, so with two sets, Caps Lock falls outside the report
  (see [Windows](#delimiters-14-2635)).

macOS and Linux (also on Android) don't treat a delimited set as one control,
which the specification requires of every parser, not only of those supporting the alternatives.

### Telling the interpretations apart

Testcase 14 combines several properties: two delimited sets, a long one, and one with an
alternative of another usage page. Testcases 26–35 change one property at a time.
Each interpretation puts Caps Lock in a different bit of the LED report,
and the tester logs every LED report, so the log shows the interpretation even when a testcase fails.
The table lists the bit of Caps Lock that the specification requires, and the bit each host used:

| # | Delimited sets | Specification | Linux 6.18 and Android (Linux 3.18) | macOS | Windows 11 |
|---|----------------|---------------|-------------------------------------|-------|------------|
| 14 | Num Lock + 4 alternatives, Caps Lock + 32-bit Tested | 1 | none | 5 | none |
| 26 | Caps Lock + Mute | 1 | 1 ✅ | 1 ✅ | 0 |
| 27 | Num Lock + Mute, before Caps Lock | 1 | 2 | 2 | 0 |
| 28 | Num Lock + Mute, Caps Lock + Stand-by | 1 | none | 2 | none |
| 29 | Caps Lock + 4 alternatives | 1 | 1 ✅ | 1 ✅ | 0 |
| 30 | Caps Lock + 32-bit Tested (Power page) | 1 | 1 ✅ | 1 ✅ | 0 |
| 31 | Mute + Caps Lock, in a 1-bit field of its own | 1 with alternatives, none without | none | 2, stays on | 0 |
| 32 | Scroll Lock + Mute, after Caps Lock | 1 | 1 ✅ | 1 ✅ | 0 |
| 33 | Scroll Lock + Mute, in the field after Caps Lock's | 1 | 1 ✅ | 1 ✅ | 1, then no report |
| 34 | Num Lock + Mute, in the field before Caps Lock's | 1 | 1 ✅ | 1, stays on | 1 ✅ |
| 35 | Caps Lock alone | 1 | 1 ✅ | 1 ✅ | 0 |

### Linux' interpretation

Linux 6.18 and Android's Linux 3.18 give the same results, the ones predicted from the parser
code of Linux 6.18 (`hid_parser_local()` in `drivers/hid/hid-core.c`). Linux ignores the Delimiter items as such, like macOS, but it takes every usage of the
first delimited set of a main item, and drops every usage from the second set's start up to the
main item, as "alternative usages". The usages beyond a field's report count are dropped
as well, at the main item.

- A set before the Caps Lock bit moves Caps Lock to bit 2 (27), as on macOS.
- With two sets, Caps Lock is in the second, so Linux drops it, together with every usage
  after it (14, 28). The LEDs of the field are the usages of the first set.
- In a 1-bit field, the second usage of a set is dropped (31: Caps Lock, 34: Mute),
  so unlike macOS, it doesn't move into the next field, and 34 passes.

So Linux doesn't support the alternative usages (31), and drops usages that aren't alternatives
at all, those after the second set.

### macOS' interpretation

macOS ignores the Delimiter items: it treats every usage of a delimited set as a usage of its own,
and assigns the usages of a data field to its bits one by one, in the order they are declared.
A set before the Caps Lock bit moves Caps Lock to a higher bit (27, 28), a set on or after it
doesn't (26, 29, 30, 32, 35). The usages beyond the field's report count aren't dropped:
they continue into the bits after the field, through padding (14) and through the next data field
(31, 34). Where such a usage lands on a bit of the next field, the two share the bit,
and the bit stays on once Caps Lock turned it on: in 31, Caps Lock moves into Scroll Lock's bit 2,
and in 34, Mute moves into Caps Lock's bit 1. So macOS doesn't support the alternative usages
either (31), and a delimited set misplaces the usages after it, even in later fields.

### Windows' interpretation

From the Windows results:

- Windows supports the alternative usages: in testcase 31, Caps Lock is only the alternative
  usage of its field, and Windows still shows the Caps Lock state.
- Every usage of a data field that contains a delimited set lands one bit lower than it should,
  wherever the set is in the field: before (27), on (26, 29, 30, 35) or after (32) the
  Caps Lock bit. The length of the set (29, 35) and the usage page of the alternative (30)
  make no difference.
- The shift crosses into the field before: in 31, Caps Lock lands in Num Lock's bit,
  which is a data field of its own. A field without a set keeps its bits (34).
- With two sets in the field (14, 28), Windows never sends Caps Lock on,
  only the report with all LEDs off. This is consistent with a shift of two bits,
  which moves Caps Lock before the first bit of the report.
- Testcase 33 doesn't fit the pattern: Windows reports Caps Lock in the right bit when it's on,
  but sends no report when it turns off. With the shift, the field after Caps Lock's would start
  in the Caps Lock bit; why that stops the report is unknown.

So Windows treats a delimited set as one control with alternatives, as specified,
but misplaces the data fields that contain one.

Until hosts handle them, the practical conclusion stays: devices shouldn't use delimiters.

## Reading the log

A passed testcase looks like this (Windows, testcase 2):

```text
[00:00:01.918,487] <inf> main: Test 2/35 started: hid-rp default report descriptor
[00:00:02.333,831] <inf> main: session 0: LED bits 2
[00:00:02.720,825] <inf> main: session 0: LED bits 0
[00:00:03.171,813] <inf> main: session 0: LED bits 2
[00:00:03.570,983] <inf> main: Test 2/35 passed: hid-rp default report descriptor (1151 ms)
```

| Line | Meaning |
|------|---------|
| `Test n/35 started` | The tester (re)enumerates with the testcase's report descriptor. |
| `session 0: LED bits <n>` | The host's LED output report: bit 0 (1) is Num Lock, bit 1 (2) is Caps Lock. The first one is the host's initial LED state, the next ones follow the two Caps Lock taps. |
| `No initial LED report from host` | The host didn't send its LED state within 2 s of opening the HID session. Not a failure: the first Caps Lock tap then only establishes the LED state. |
| `Test n/35 passed` | The Caps Lock LED toggled after both taps. The time is measured from the first tap. |

The USB configuration changes, the session opening and the taps are logged at debug level.

## Windows

22 of 35 testcases passed.
Windows sends the LED state right after the session opens, except for the rejected descriptors.

### Rejected descriptors: 3, 6, 18

Windows enumerates the device, but doesn't use the HID interface:
no LED report arrives, and the input endpoint isn't read,
so the Caps Lock release can't even be queued (`-16` is `EBUSY`):

```text
[00:00:03.771,636] <inf> main: Test 3/35 started: An Input item with a data size of zero bytes
[00:00:06.274,963] <wrn> main: No initial LED report from host
[00:00:07.778,564] <err> main: Key 0x39 release not sent: -16, the host may see it stuck
[00:00:09.980,773] <err> main: Test 3/35 failed: An Input item with a data size of zero bytes (LED toggled 0/2 times)
```

- **3**: the key code array is an Input item with no data bytes, which the HID specification allows
  for a field that is all default values.
- **6**: the LED usages are 32-bit extended usages, after a Pop that restores an empty global state,
  so no usage page is in effect. Testcase 8, the same with a dummy usage page, passes.
- **18**: item data in more bytes than the value needs (2-byte usage pages, 4-byte report sizes,
  counts and logical limits, multi-byte main item data).

The tester then detaches while Windows has suspended the unused device.
This needs the [Zephyr driver patches](README.md#zephyr-driver-patches): without them, the detach hangs.

### Delimiters: 14, 26–35

Windows reports Caps Lock in bit 0 (`LED bits 1`) for most of the delimiter testcases.
In testcase 26, Caps Lock is on at the start, and the tap turns it off:

```text
[00:01:03.466,796] <inf> main: Test 26/35 started: delimited set of two LED usages on the Caps Lock bit
[00:01:03.879,974] <inf> main: session 0: LED bits 1
[00:01:04.269,958] <inf> main: session 0: LED bits 0
[00:01:06.670,257] <err> main: Test 26/35 failed: delimited set of two LED usages on the Caps Lock bit (LED toggled 0/2 times)
```

The tester only counts a change of bit 1, so it waits for the LED report in vain,
and stops after the first tap. Testcases 27, 29–32 and 35 look the same,
starting with `0` or `1` depending on the Caps Lock state the previous testcase left.

With two delimited sets (14, 28), Windows sends no initial report while Caps Lock is on,
the tap turns it off with an all-off report, and the second tap turns it on without one:

```text
[00:01:10.274,993] <inf> main: Test 28/35 started: two delimited sets of two LED usages, the second on the Caps Lock bit
[00:01:12.777,648] <wrn> main: No initial LED report from host
[00:01:13.079,833] <inf> main: session 0: LED bits 0
[00:01:15.931,274] <err> main: Test 28/35 failed: two delimited sets of two LED usages, the second on the Caps Lock bit (LED toggled 1/2 times)
```

In testcase 33, Caps Lock is in the right bit, but the tap that turns it off gets no report:

```text
[00:01:29.748,321] <inf> main: Test 33/35 started: delimited set of two LED usages in a data field after the Caps Lock bit's field
[00:01:30.186,614] <inf> main: session 0: LED bits 2
[00:01:32.951,751] <err> main: Test 33/35 failed: delimited set of two LED usages in a data field after the Caps Lock bit's field (LED toggled 0/2 times)
```

The next testcase starts with Caps Lock off, so the tap did reach Windows.
See [Delimiters](#windows-interpretation) for the interpretation.

## macOS

23 of 35 testcases passed.
macOS never sends the LED state when the session opens, only after a Caps Lock press,
so every testcase logs `No initial LED report from host`.

### Keyboard Setup Assistant: 1

macOS requests a non-zero idle rate, by which the tester recognizes it.
On the first testcase it then waits for Button 2, to answer the Keyboard Setup Assistant
(see [macOS](README.md#macos)), before tapping Caps Lock.
macOS only shows the assistant the first time the tester is connected, and remembers the keyboard
type for its VID/PID. This Mac already knew the tester, so no assistant appeared,
and the button press only ended the wait:

```text
[00:07:04.025,390] <inf> main: Test 1/35 started: HID standard report descriptor
[00:07:06.327,819] <wrn> main: No initial LED report from host
[00:07:06.327,850] <inf> main: macOS-style idle rate detected. Press INPUT_KEY_1 to answer the Keyboard Setup Assistant.
[00:07:56.862,731] <inf> main: session 0: LED bits 2
[00:07:57.236,724] <inf> main: session 0: LED bits 0
[00:07:57.634,185] <inf> main: Test 1/35 passed: HID standard report descriptor (1151 ms)
```

The 50 s before the first LED report is the wait for the button press,
and isn't part of the test time.

### 32-bit extended application usage: 4, 5, 7

When the keyboard application collection's usage is a 32-bit extended usage
(`Generic Desktop: Keyboard` as `0x00010006`), macOS doesn't react to Caps Lock.
32-bit extended usages on the data fields work (6, 8), so it is the collection's usage
that macOS doesn't resolve.

### One usage for several data fields: 13

When a data field has more items than usages, the last usage applies to the remaining items.
Testcases 12 and 13 both have 3 one-bit fields with a single Caps Lock usage,
placed so that the Caps Lock key code (`0x39`) sets the first bit in 12, and the third bit in 13.
macOS passes 12 and fails 13: it only assigns the usage to the first item.

### Delimiters: 14, 26–35

In testcase 14, macOS reacts to Caps Lock, but puts the Caps Lock state in bit 5 of the LED report,
which is padding in the descriptor:

```text
[00:08:47.895,477] <inf> main: Test 14/35 started: usage delimiters on non-array data fields
[00:08:50.198,028] <wrn> main: No initial LED report from host
[00:08:50.578,277] <inf> main: session 0: LED bits 32
[00:08:50.951,263] <inf> main: session 0: LED bits 0
[00:08:53.351,745] <err> main: Test 14/35 failed: usage delimiters on non-array data fields (LED toggled 1/2 times)
```

The descriptor lists 10 usages for the 5 LED bits, two delimited sets and three plain ones.
Caps Lock is the 6th usage in the list, so macOS ignores the delimiters,
and assigns the usages one by one, past the end of the field.
The first report only establishes the LED state, hence `1/2`.

Testcases 26–35 confirm this: a set before the Caps Lock bit moves Caps Lock to bit 2
(`LED bits 4`), as in testcase 27:

```text
[00:09:43.163,452] <inf> main: Test 27/35 started: delimited set of two LED usages before the Caps Lock bit
[00:09:45.465,911] <wrn> main: No initial LED report from host
[00:09:45.845,794] <inf> main: session 0: LED bits 4
[00:09:46.219,787] <inf> main: session 0: LED bits 0
[00:09:48.619,384] <err> main: Test 27/35 failed: delimited set of two LED usages before the Caps Lock bit (LED toggled 1/2 times)
```

In testcase 34, the set is in a 1-bit field before Caps Lock's field. Its second usage, Mute,
continues into Caps Lock's bit, which then stays on after the second tap:

```text
[00:10:14.751,861] <inf> main: Test 34/35 started: delimited set of two LED usages in a data field before the Caps Lock bit's field
[00:10:17.054,321] <wrn> main: No initial LED report from host
[00:10:17.433,929] <inf> main: session 0: LED bits 2
[00:10:17.807,922] <inf> main: session 0: LED bits 2
[00:10:20.207,794] <err> main: Test 34/35 failed: delimited set of two LED usages in a data field before the Caps Lock bit's field (LED toggled 1/2 times)
```

Testcase 31 is the same, with Caps Lock as the second usage of the set,
continuing into Scroll Lock's bit 2 (`LED bits 4` after both taps).
See [Delimiters](#macos-interpretation) for the interpretation.

### Usage page after data usages: 15, 16, 17

A 16-bit usage takes the usage page in effect when the main item is parsed, not when the usage
is declared. In these testcases the LED usage limits come before the `LEDs` usage page,
while the keyboard usage page is still in effect from the key codes.
macOS doesn't react to Caps Lock: it applies the usage page that is in effect at the usage.
The same placements for the application usage (9, 10, 11) pass.

## Android

25 of 35 testcases passed.
Android sends the LED state right after enumeration, before the tester's first tap,
except for the descriptors in which it finds no LEDs.
The descriptor parsing is done by the Linux kernel's HID driver, version 3.18.66 on this device.

### Usage page after application usage: 9, 10, 11

Android sends the LED report at enumeration, but never reads the input endpoint,
so the Caps Lock press isn't delivered, and the release can't be queued (`-16` is `EBUSY`):

```text
[00:12:48.768,035] <inf> main: Test 9/35 started: application usage first, usage page after
[00:12:49.134,826] <inf> main: session 0: LED bits 0
[00:12:50.672,119] <err> main: Key 0x39 release not sent: -16, the host may see it stuck
[00:12:52.874,328] <err> main: Test 9/35 failed: application usage first, usage page after (LED toggled 0/2 times)
```

Linux kernels before 5.3 combine a 16-bit usage with the usage page that is in effect at the
Usage item, instead of at the main item (changed by the kernel commit
"HID: core: move Usage Page concatenation to Main item").
The application collection's usage then isn't `Generic Desktop: Keyboard`,
Linux doesn't create a keyboard input device for it,
and with no input device opened, it doesn't poll the input endpoint.

### Usage page after data usages: 15, 16, 17

The same parser behavior, applied to the LED usages: they get the keyboard usage page (15)
or the dummy page (16, 17), so the descriptor has no LEDs.
Android sends no LED report at all, not even after the Caps Lock press,
the same failure as on macOS:

```text
[00:13:08.498,657] <inf> main: Test 15/35 started: data usages first, usage page after
[00:13:10.901,214] <wrn> main: No initial LED report from host
[00:13:13.604,034] <err> main: Test 15/35 failed: data usages first, usage page after (LED toggled 0/2 times)
```

### Delimiters: 14

Android sends the LED report at enumeration and reads the input,
but doesn't send a new LED report after Caps Lock:

```text
[00:13:05.194,732] <inf> main: Test 14/35 started: usage delimiters on non-array data fields
[00:13:05.558,990] <inf> main: session 0: LED bits 0
[00:13:08.298,034] <err> main: Test 14/35 failed: usage delimiters on non-array data fields (LED toggled 0/2 times)
```

This matches the Linux HID parser, which only uses the usages before the second delimiter set,
and ignores the rest as alternatives.
The five LED bits then get the Num Lock alternatives of the first set, and none of them Caps Lock.

Testcases 26–35 confirm this. A set before the Caps Lock bit moves Caps Lock to bit 2
(`LED bits 4`), and the tester, waiting for bit 1, stops after the first tap:

```text
[00:13:40.191,650] <inf> main: Test 27/35 started: delimited set of two LED usages before the Caps Lock bit
[00:13:40.566,864] <inf> main: session 0: LED bits 0
[00:13:41.096,862] <inf> main: session 0: LED bits 4
[00:13:43.294,952] <err> main: Test 27/35 failed: delimited set of two LED usages before the Caps Lock bit (LED toggled 0/2 times)
```

In testcase 31, Linux drops Caps Lock, the second usage of the 1-bit field's set.
The tap still makes Android send an LED report, without Caps Lock:

```text
[00:13:50.305,084] <inf> main: Test 31/35 started: (informational) delimited set with Caps Lock as the alternative usage
[00:13:50.664,306] <inf> main: session 0: LED bits 0
[00:13:51.209,320] <inf> main: session 0: LED bits 0
[00:13:53.408,355] <err> main: Test 31/35 failed: (informational) delimited set with Caps Lock as the alternative usage (LED toggled 0/2 times)
```

Testcase 28 looks like testcase 14: Caps Lock is in the second set, and isn't mapped.
See [Delimiters](#linux-interpretation) for the interpretation.

## Linux

31 of 35 testcases passed.

The tester ran on the Linux machine itself, as the `native_sim` USB/IP variant:
Zephyr's USB host stack enumerates the tester on a virtual bus, and exports it over USB/IP,
and Linux attaches it with its `vhci-hcd` driver, using
[`usbip-attach.sh`](README.md#usbip) to attach it again for every testcase.
USB/IP only replaces the host controller: the descriptors are parsed by the Linux 6.18 HID driver,
as for a device on a USB port. Compared to the hardware testers:

- The device runs at high speed, not full speed.
- WSL has no desktop session: the Linux console keyboard handler toggles the Caps Lock LED.

Linux sends the LED state as soon as it opens the device.
It drops the input reports that arrive in the first 50 ms after that, and over USB/IP,
a Caps Lock press right after the first LED report would come that soon.
This is why the tester waits 300 ms before the first tap (`HOST_SETTLE_TIME`).

### Delimiters: 14

Linux sends the initial LED report and reads the input, but doesn't send a new LED report
after Caps Lock:

```text
[00:00:32.250,238] <inf> main: Test 14/35 started: usage delimiters on non-array data fields
[00:00:33.371,240] <inf> main: session 0: LED bits 0
[00:00:36.150,273] <err> main: Test 14/35 failed: usage delimiters on non-array data fields (LED toggled 0/2 times)
```

The input device Linux creates for the descriptor has the Num Lock, Mute and Sleep LEDs
(`/sys/class/input/input<n>/capabilities/led` is `a1`): the LED codes Linux has for the usages
of the first delimited set (Num Lock, Mute, Stand-by), and no Caps Lock LED.

Testcases 26–35 give the same results as on Android, with the same LED reports,
e.g. Caps Lock in bit 2 for testcase 27:

```text
[00:01:06.550,498] <inf> main: Test 27/35 started: delimited set of two LED usages before the Caps Lock bit
[00:01:07.711,500] <inf> main: session 0: LED bits 0
[00:01:08.054,500] <inf> main: session 0: LED bits 4
[00:01:10.450,533] <err> main: Test 27/35 failed: delimited set of two LED usages before the Caps Lock bit (LED toggled 0/2 times)
```

In testcase 31, Linux has no Caps Lock LED, but the Caps Lock press itself is delivered:
the console's Caps Lock turns on, and testcase 32's keyboard receives that state
before the tester's first tap:

```text
[00:01:23.750,642] <inf> main: Test 32/35 started: delimited set of two LED usages after the Caps Lock bit
[00:01:24.970,644] <inf> main: session 0: LED bits 0
[00:01:25.040,644] <inf> main: session 0: LED bits 2
[00:01:25.353,644] <inf> main: session 0: LED bits 0
[00:01:25.850,644] <inf> main: session 0: LED bits 2
[00:01:26.200,661] <inf> main: Test 32/35 passed: delimited set of two LED usages after the Caps Lock bit (1150 ms)
```

The tester compares the LED state just before each tap, so testcase 32 still passes.
See [Delimiters](#linux-interpretation) for the interpretation.

### Usage page placement: 9, 10, 11, 15, 16, 17

These pass, unlike on Android's Linux 3.18:
the kernel commit "HID: core: move Usage Page concatenation to Main item" (Linux 5.3)
combines a 16-bit usage with the usage page in effect at the main item, as the specification
requires.
