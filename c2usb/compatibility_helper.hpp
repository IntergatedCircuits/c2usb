// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "c2usb.hpp"

namespace c2usb
{
// very basic function traits
template <typename T>
struct function_traits;

template <typename TRet, typename... Args>
struct function_traits<TRet (*)(Args...)>
{
    using return_type = TRet;
    using arg_types = std::tuple<Args...>;
    static constexpr std::size_t ARG_COUNT = sizeof...(Args);
};

template <typename Func>
constexpr auto function_arg_count([[maybe_unused]] Func func)
{
    return function_traits<Func>::ARG_COUNT;
}

template <typename Func, typename... Args>
auto invoke_function(Func func, Args&&... args)
{
    constexpr std::size_t func_arg_count = function_traits<Func>::ARG_COUNT;
    auto args_tuple = std::forward_as_tuple(std::forward<Args>(args)...);

    // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): forwarded in the body
    return []<typename Tuple, std::size_t... INDICES>(Func func, Tuple&& args_tuple,
                                                      std::index_sequence<INDICES...>)
    {
        // NOLINTNEXTLINE(bugprone-use-after-move): each element is forwarded once
        return func(std::get<INDICES>(std::forward<Tuple>(args_tuple))...);
    }(func, std::move(args_tuple), std::make_index_sequence<func_arg_count>{});
}

} // namespace c2usb
