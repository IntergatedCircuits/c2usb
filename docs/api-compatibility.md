# How to maintain compatibility with a changing API

c2usb's Zephyr integration is built from one source tree against several Zephyr releases, and against Zephyr `main`. The Zephyr C APIs it uses keep changing between those versions: functions gain arguments, structs gain or lose fields, and callbacks change signature. This document collects the C++ techniques that `udc_mac` and `cdc_ncm_ethernet` already use to handle this without `#if` version checks. It then proposes techniques for kinds of API change that the code hasn't met yet.

The same approach works for any C API that c2usb wraps, such as MCUX or a BLE stack, not just for Zephyr.

## Principles

1. **Detect the shape of the API, not the version number.** A check such as "does `udc_data` have a `setup_valid` member" stays correct for every release, for backports, and for `main` between releases. A check such as `ZEPHYR_VERSION_CODE >= ZEPHYR_VERSION(4, 5, 0)` is wrong for `main` before the tag, and wrong for downstream forks that backport a change. Use version numbers only when the change can't be seen in the API's shape (see [Semantics changed, signature unchanged](#semantics-changed-signature-unchanged)).
2. **Turn each detection into one named `constexpr bool` or concept**, defined next to the code that depends on it. Name it after the property it detects (`udc_init_has_ctx`, `udc_managed_ctrl`), not after a version.
3. **Link the upstream change** in a comment next to the detection. When the oldest supported Zephyr version moves past that change, the fallback can be found and deleted.
4. **Keep the checks dependent on a template parameter.** C++ only treats an invalid expression as "false" (instead of a compile error) during template substitution. Every detection below is therefore a template or a concept, even when there's only one type it'll ever be used with.
5. **Prefer compile-time selection** (`if constexpr`, constrained overloads, partial specialization) over runtime checks. The unused path costs no code size, and a mistake shows up as a build error instead of a field bug.

## Techniques already in use

### 1. Optional struct member, with a default value

**Problem:** a newer Zephyr adds a field to a C struct, for example a new capability flag in `udc_device_caps`. Older versions don't have it.

**Solution:** a concept that checks the member exists, and two overloads of an accessor function. The constrained overload reads the field. The unconstrained one returns a default. Overload resolution prefers the more constrained candidate when both are viable.

[udc_mac.cpp:17-37](../c2usb/usb/df/vendor/zephyr/udc_mac.cpp#L17-L37) wraps this in a macro, so each new flag is one line:

```cpp
#define UDC_CAPS_FLAG(tret, name, defvalue)                                                        \
    template <typename T>                                                                          \
    concept Concept_##name = requires(T t) {                                                       \
        { t.name } -> std::convertible_to<tret>;                                                   \
    };                                                                                             \
    template <Concept_##name T>                                                                    \
    constexpr auto name(const T& obj) { return obj.name; }                                        \
    template <typename T>                                                                          \
    constexpr auto name(const T&) { return defvalue; }

UDC_CAPS_FLAG(bool, can_detect_vbus, false)
UDC_CAPS_FLAG(int, mps0, 3)
```

The call site reads `can_detect_vbus(udc_caps(dev))` on every Zephyr version. The `std::convertible_to<tret>` check also catches the case where a later version keeps the field name but changes its meaning to an incompatible type.

### 2. Struct member as a marker for a different behavior model

**Problem:** [zephyr#103493](https://github.com/zephyrproject-rtos/zephyr/pull/103493) changed who owns the control endpoint buffers. Older UDC drivers expect the stack to queue the SETUP, DATA, and STATUS buffers. Newer ones manage them themselves. There is no single function to wrap; dozens of lines across the class behave differently.

**Solution:** find a struct member that exists in only one of the models, turn its presence into one `constexpr bool`, and branch on it with `if constexpr` ([udc_mac.cpp:63-67](../c2usb/usb/df/vendor/zephyr/udc_mac.cpp#L63-L67)):

```cpp
// https://github.com/zephyrproject-rtos/zephyr/pull/103493
template <typename T>
concept udc_data_has_setup_valid = requires(T t) { t.setup_valid; };
constexpr bool udc_managed_ctrl = !udc_data_has_setup_valid<::udc_data>;

if constexpr (not udc_managed_ctrl)
{
    setup_buf_ = udc_ep_buf_alloc(dev_, endpoint::address::control_out(), ctrl_ep_min_rx);
    ...
}
```

When the version-dependent code paths are large, put each one in its own function, as `process_ctrl_ep_event()` (managed) and `process_ctrl_ep()` (legacy) do in [udc_mac.cpp:625-640](../c2usb/usb/df/vendor/zephyr/udc_mac.cpp#L625-L640).

**Caveat:** outside a template, `if constexpr` still compiles the discarded branch. It only skips instantiating templates inside it. Every name used in the discarded branch must therefore still be declared, and if it's called, it must link. The next technique handles that.

### 3. Weak declarations for functions that may not exist

**Problem:** the legacy branch calls `udc_purge_queues()` and `udc_ep_queue_is_empty()`. These functions don't exist in Zephyr versions that use the managed model, so the discarded `if constexpr` branch fails to compile, or fails to link.

**Solution:** declare them in c2usb with `__attribute__((weak))` ([udc_mac.cpp:68-72](../c2usb/usb/df/vendor/zephyr/udc_mac.cpp#L68-L72)):

```cpp
extern "C"
{
    int udc_purge_queues(const ::device* dev) __attribute__((weak));
    bool udc_ep_queue_is_empty(const ::device* dev, const uint8_t ep) __attribute__((weak));
}
```

The declaration satisfies the compiler. When Zephyr doesn't define the symbol, the weak reference resolves to null instead of failing the link. The code must never call the function on such a version, which the `if constexpr` guarantees.

The same mechanism also provides **optional application hooks**. [cdc_ncm_ethernet.cpp:16-17](../c2usb/usb/df/vendor/zephyr/cdc_ncm_ethernet.cpp#L16-L17) declares `c2usb_cdc_ncm_ethernet_get_mac()` weak, and calls it only if its address isn't null ([cdc_ncm_ethernet.cpp:53-57](../c2usb/usb/df/vendor/zephyr/cdc_ncm_ethernet.cpp#L53-L57)).

**Caveats:**
- The redeclaration must match Zephyr's declaration exactly. If the two disagree, the compiler reports a conflict, which at least fails loudly.
- When a weak declaration is the only way to call a function, a check for a null address is the only thing that prevents a call to address 0. Pair it with a compile-time guarantee wherever possible.

### 4. Function arity: detect, then call with the matching number of arguments

**Problem:** `udc_init()` gained a third `const void* ctx` argument, which is handed back to the event callback.

**Solution:** minimal function traits in [compatibility_helper.hpp](../c2usb/compatibility_helper.hpp). `function_arg_count()` reads the arity from the function pointer type, and `invoke_function()` passes only as many of the given arguments as the function accepts:

```cpp
constexpr bool udc_init_has_ctx = c2usb::function_arg_count(udc_init) == 3;

// udc_mac::init(): passes `this` only when udc_init() takes it
invoke_function(udc_init, dev_, udc_mac_event_dispatch, this);
```

The arguments that only the newer API takes must therefore come last. That holds here, because C APIs usually add parameters at the end.

### 5. Constrained overloads for code that only compiles in one version

**Problem:** with the context argument, the event callback gets its `udc_mac*` back from `udc_get_event_ctx()`. Without it, `udc_mac` must keep a registry of instances and search it by device. `udc_get_event_ctx()` doesn't exist in older versions, so a plain `if constexpr` branch outside a template won't compile (see the caveat in technique 2).

**Solution:** two function templates selected with `requires` clauses ([udc_mac.cpp:41-61](../c2usb/usb/df/vendor/zephyr/udc_mac.cpp#L41-L61)):

```cpp
template <typename T>
udc_mac* get_event_ctx(T* dev)
    requires(udc_init_has_ctx)
{
    return static_cast<udc_mac*>(const_cast<void*>(udc_get_event_ctx(dev)));
}

template <typename T>
udc_mac* get_event_ctx(T* dev)
    requires(!udc_init_has_ctx)
{
    /* search the mac_ptrs registry */
}
```

The template parameter `T` exists only to make the call `udc_get_event_ctx(dev)` dependent. Name lookup for a dependent call is postponed until instantiation, and the first overload is never instantiated on a version where the function is missing. A `requires` clause also needs a templated function, because a non-template function can't have one.

The fallback registry (`mac_ptrs`, a fixed array of `std::atomic<udc_mac*>`) is marked `[[maybe_unused]]`, so the newer version compiles without a warning. `set_driver_ctx()` and the destructor return early with `if constexpr (udc_init_has_ctx)`, so the registry is never touched on that version.

### 6. Callback signature adapter, chosen by partial specialization

**Problem:** Zephyr 4.5 added a `net_if*` parameter to most `ethernet_api` callbacks. The driver functions shouldn't be duplicated for each signature.

**Solution:** a class template that is specialized on the type of the API member, obtained with `decltype` ([cdc_ncm_ethernet.cpp:270-292](../c2usb/usb/df/vendor/zephyr/cdc_ncm_ethernet.cpp#L270-L292)):

```cpp
template <auto FUNC, typename TApiFunc>
struct ethernet_api_adapter
{
    static constexpr auto call = FUNC; // signatures already match
};
template <auto FUNC, typename TRet, typename... Args>
struct ethernet_api_adapter<FUNC, TRet (*)(const ::device*, ::net_if*, Args...)>
{
    // Zephyr 4.5 added a net_if* argument to the ethernet_api callbacks,
    // this wrapper drops it, so the same driver functions fit both API versions
    static TRet call(const ::device* dev, ::net_if*, Args... args) { return FUNC(dev, args...); }
};
#define ETHERNET_API_FUNC(member, func) \
    ethernet_api_adapter<func, decltype(::ethernet_api::member)>::call

extern const ::ethernet_api c2usb_cdc_ncm_ethernet_api = {
    .start = ETHERNET_API_FUNC(start, cdc_ncm_ethernet::driver_start),
    ...
};
```

Useful properties:
- The wrapper's address is a constant expression, so the API table stays `const` and constant-initialized, and can be placed in flash.
- The wrapper is a static member function with no captures. It needs no storage and is usually inlined into a tail call.
- The adapter is keyed on the *target* signature that `decltype(::ethernet_api::member)` reports. Each member is checked separately, so a release that changes only some of the callbacks is also handled.

### 7. Mirroring a C struct layout, guarded by `static_assert`

**Problem:** Zephyr's device macros (`ETH_NET_DEVICE_DT_INST_DEFINE` and the devicetree `DT_INST_*` family) allocate the driver data as a C object, from a C translation unit. The driver itself is a C++ class with virtual functions, and it should be constructed in that storage.

**Solution:** split the code into three parts:
- [cdc_ncm_ethernet_data.h](../c2usb/usb/df/vendor/zephyr/cdc_ncm_ethernet_data.h) defines the data as a C struct, plus a `..._driver_data` wrapper that adds a `void* vtable` slot at the front.
- [cdc_ncm_ethernet.c](../c2usb/usb/df/vendor/zephyr/cdc_ncm_ethernet.c) instantiates the devices with the Zephyr macros. These macros are only maintained and tested as C, so they stay in a C translation unit.
- The C++ class privately inherits the C struct, is constructed with placement `new` into `dev->data`, and `static_assert`s that its size and alignment still match the C wrapper ([cdc_ncm_ethernet.hpp:119-123](../c2usb/usb/df/vendor/zephyr/cdc_ncm_ethernet.hpp#L119-L123)).

The same guard is used wherever c2usb reinterprets a Zephyr type:
- `queue_task()` stores an `etl::delegate` inside a `udc_event`, after checking that `type` is the first member and that the delegate fits in the rest ([udc_mac.cpp:557-558](../c2usb/usb/df/vendor/zephyr/udc_mac.cpp#L557-L558)).
- `rx_datagram()` views a C `{ptr, len}` pair as a `std::span` after checking size and alignment ([cdc_ncm_ethernet.hpp:106-111](../c2usb/usb/df/vendor/zephyr/cdc_ncm_ethernet.hpp#L106-L111)).

If an upstream change breaks one of these assumptions, the build stops at the `static_assert`. Without the assert, the memory would be corrupted at runtime.

### 8. Kconfig symbols for configuration, not for versions

`#if CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED` (in [udc_mac.hpp:21](../c2usb/usb/df/vendor/zephyr/udc_mac.hpp#L21) and around `udc_test_mode()`) and `#if CONFIG_C2USB_CDC_NCM_ETHERNET_PROMISC_MODE` select *features*, and the symbols exist in every supported version. That's the right use of the preprocessor. A Kconfig symbol shouldn't be used as a stand-in for "this is a newer Zephyr".

## Further problems and their C++ solutions

The following kinds of API change haven't happened to c2usb yet, but are common in Zephyr's history. The snippets were checked with GCC in C++20 mode; Zephyr's types are replaced by stand-ins.

### A new or renamed enumerator

**Problem:** a new event type (here the hypothetical `UDC_EVT_FOO`) is added to a C `enum`, or an existing enumerator is renamed. Enumerators of a C enum are global names, so a member check doesn't apply.

**Solution:** since C++11, an enumerator of an *unscoped* enum can also be named through its enum type (`E::NAME`). That makes it detectable with a concept:

```cpp
template <typename E>
concept has_evt_foo = requires { E::UDC_EVT_FOO; };

if constexpr (has_evt_foo<::udc_event_type>) { ... }
```

Inside a `switch`, a `case` for an enumerator that may not exist can't be guarded with `if constexpr`. Move the handling into a constrained helper function (as in technique 5), or put a check before the switch:

```cpp
template <typename E>
bool is_foo(E type)
{
    if constexpr (requires { E::UDC_EVT_FOO; }) { return type == E::UDC_EVT_FOO; }
    else { return false; }
}
```

For a rename, write an accessor overload pair (technique 1) that returns whichever name exists.

### A function renamed or replaced

**Problem:** `foo_old(dev)` becomes `foo_new(dev)`, or a function moves into a different header.

**Solution:** detect the callable with a concept whose call is *dependent*, so a missing name isn't an error:

```cpp
template <typename D>
concept has_foo_new = requires(const D* d) { foo_new(d); };

template <typename D>
auto foo(const D* dev)
{
    if constexpr (has_foo_new<D>) { return foo_new(dev); }
    else { return foo_old(dev); }
}
```

This works because argument-dependent lookup for `const ::device*` searches the global namespace, where Zephyr's C functions live. For a header that moved, select the include with `__has_include(<zephyr/new/path.h>)`. For a function that is really a macro (common for `sys_*` and `K_*` helpers), C++ can't see it. Use `#ifdef`, wrapped in one compatibility header.

### Return type changed

**Problem:** a function that used to return `void` now returns `int` (an error code), or the other way around.

**Solution:** normalize the result in a wrapper:

```cpp
template <typename F, typename... Args>
int call_as_errno(F f, Args&&... args)
{
    if constexpr (std::is_void_v<std::invoke_result_t<F, Args...>>)
    {
        f(std::forward<Args>(args)...);
        return 0;
    }
    else
    {
        return f(std::forward<Args>(args)...);
    }
}
```

A natural extension is a `c2usb::invoke_function()` overload that does this together with the argument-count handling of technique 4.

### Parameter type changed

**Problem:** a parameter changes from `uint8_t` to an `enum`, from `int` to `size_t`, or gains `const`. The c2usb call site passes the old type, and the conversion is a narrowing error or a warning.

**Solution:** read the expected type from the function's own signature, and convert explicitly. `c2usb::function_traits` already exposes `arg_types`:

```cpp
using ep_t = std::tuple_element_t<1, c2usb::function_traits<decltype(&udc_ep_set_halt)>::arg_types>;
udc_ep_set_halt(dev_, static_cast<ep_t>(addr));
```

For callbacks that c2usb provides to Zephyr, extend the adapter of technique 6 with another partial specialization for the new signature. A pointer that becomes `const`, such as `device*` to `const device*`, needs no adapter in the "add const" direction, because the conversion is implicit for arguments. In the other direction, add a specialization that removes `const`.

### Parameter added somewhere other than at the end

**Problem:** `invoke_function()` only drops trailing arguments. A parameter inserted in the middle needs a different argument order.

**Solution:** test which form is invocable, and call that one:

```cpp
if constexpr (std::is_invocable_v<decltype(&foo), const ::device*, ::net_if*, int>)
{
    foo(dev, netif, value);
}
else
{
    foo(dev, value);
}
```

`std::is_invocable_v` takes the function's type as a template argument, so the check is dependent even outside a template. The call in the discarded branch, however, is not. It must still compile, which is only true if the two forms differ in a way both calls tolerate. When they don't, move each call into its own constrained template, as in technique 5.

### Designated initializers and C struct field order

**Problem:** C++20 designated initializers must name fields in declaration order, and every named field must exist. `c2usb_cdc_ncm_ethernet_api` is written with designated initializers, so it breaks if Zephyr reorders `ethernet_api`, or removes or renames one of the callbacks set there. C, from which Zephyr itself is built, tolerates any order.

**Solution:** build the struct in a `constexpr` lambda, and assign the fields one by one. A generic lambda (`auto&`) makes the member checks dependent, so a missing member is simply skipped. The result is still constant-initialized and can live in flash:

```cpp
extern const ::ethernet_api c2usb_cdc_ncm_ethernet_api = [] {
    ::ethernet_api api{};
    api.iface_api.init = cdc_ncm_ethernet::driver_iface_init;
    api.send = cdc_ncm_ethernet::driver_send;
    [](auto& a) {
        if constexpr (requires { a.get_stats; })
        {
            a.get_stats = ETHERNET_API_FUNC(get_stats, cdc_ncm_ethernet::driver_get_stats);
        }
    }(api);
    return api;
}();
```

Assigning the fields one by one also makes it easy to set a newly added optional callback only where it exists.

### Field renamed, or turned into a different representation

**Problem:** a field is renamed, for example if `caps.hs` became a hypothetical `caps.max_speed`, or a set of `bool` bitfields is replaced by a flags word.

**Solution:** one accessor overload set (technique 1) with a constrained overload for *each* known shape, so the caller asks for the *meaning* (`is_high_speed(caps)`) and not the field. If both shapes could ever be present at the same time, make the constraints mutually exclusive (`requires has_a<T> && !has_b<T>`), so the call is never ambiguous. For write access, have the accessor return a setter lambda, or write a separate `set_...()` overload pair. A bitfield can't be bound to a reference.

### A callback loses its context pointer

**Problem:** the reverse of technique 5. A callback that used to carry a `void* user_data` no longer does, or an API never had one and c2usb needs to support several instances.

**Solution:** for a small, known number of instances, use the fixed `std::atomic` registry that `udc_mac` already uses, searched by a key that the callback does receive (usually the `device*`). When the key is a struct that Zephyr embeds, such as `k_work`, recover the owner with `CONTAINER_OF`. `cdc_ncm_ethernet::perform_work_handler()` does this. Don't use a single static "current instance" pointer, because it silently breaks the second instance.

### A C struct that C++ mirrors gains a field

**Problem:** technique 7 depends on the C++ class having exactly the C layout. Duplicating Zephyr's fields in a C++ class would break as soon as Zephyr adds a field.

**Solution:** always *inherit* or *contain* the C struct instead of copying its fields, and keep the `static_assert`s on size, alignment, and, where a cast depends on it, `offsetof`. Value-initialize the C struct (`::c2usb_cdc_ncm_ethernet{}`), so fields added later start zeroed even when c2usb doesn't know about them.

### Kconfig symbol renamed

**Problem:** `CONFIG_FOO` is renamed to `CONFIG_BAR` upstream, and c2usb's code or Kconfig refers to the old name.

**Solution:** in C++, `IS_ENABLED(CONFIG_FOO) || IS_ENABLED(CONFIG_BAR)` works with either name, because `IS_ENABLED()` evaluates to 0 for an undefined symbol. Define it once, as a `constexpr bool` in a compatibility header. Don't do the same in c2usb's own Kconfig files: Zephyr's Kconfig processing treats a reference to an undefined symbol as an error, so a Kconfig file can't name a symbol that only exists in some versions.

### Deprecated API

**Problem:** Zephyr marks a function `__deprecated` one release before removing it. Builds with `-Werror` fail, even though the code is still correct.

**Solution:** detect the replacement (see [A function renamed or replaced](#a-function-renamed-or-replaced)), and call the deprecated function only in the fallback branch. Put that branch inside a constrained template, so it's only compiled on versions where the replacement is missing. Locally suppressing `-Wdeprecated-declarations` with `#pragma GCC diagnostic` is a last resort. It hides the next deprecation as well.

### Semantics changed, signature unchanged

**Problem:** a function keeps its exact signature but changes behavior. For example, it now takes ownership of a buffer, or it is now allowed to be called from an ISR. No type-level check can see that.

**Solution, in order of preference:**
1. Look for a *related* shape change that shipped in the same upstream PR, such as a new struct field, a new enumerator, or a new Kconfig symbol, and detect that instead. `udc_managed_ctrl` (technique 2) works this way: the control buffer ownership changed together with the `udc_data::setup_valid` field.
2. Write code that is correct under both behaviors, for example by taking an extra reference that the callee may or may not release.
3. As a last resort, compare `ZEPHYR_VERSION_CODE` (from `<zephyr/version.h>`) against `ZEPHYR_VERSION(major, minor, patch)`. Wrap the comparison in a named `constexpr bool` that states the behavior, and link the upstream PR. Note that this gives the wrong answer for `main` builds made between the merge and the next version bump.

## Checklist for a new compatibility shim

- [ ] The check detects the API's shape, not a version number. If a version number is unavoidable, the reason is written down.
- [ ] The check is dependent on a template parameter, or is a concept, so that a missing name evaluates to false instead of failing the build.
- [ ] The result is a named `constexpr bool`, concept, or overload set that is defined once, next to the code that uses it.
- [ ] A comment links the upstream PR or commit.
- [ ] Code in a discarded branch still compiles and links on every version (with weak declarations or constrained templates).
- [ ] Every reinterpretation of a Zephyr type is guarded by `static_assert`.
- [ ] The oldest and the newest supported Zephyr versions both build, and preferably one version in between too.
