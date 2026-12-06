// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <iterator>
#include <ostream>
#include <type_traits>

namespace c2usb
{
template <typename T>
struct array_to_ref_decay
{
  private:
    using unref_t = std::remove_reference_t<T>;

  public:
    using type = std::conditional_t<
        std::is_array_v<unref_t>,
        typename std::add_lvalue_reference_t<typename std::remove_extent_t<unref_t>>, T>;
};
template <class T>
using array_to_ref_decay_t = array_to_ref_decay<T>::type;

/// @brief  Creates an array that stores the pointers in a nullptr terminated array.
/// @tparam T: shared type of all pointed arguments
/// @tparam Args: argument types (deduced)
/// @param  args: parameter pack of references to store
/// @return std::array of pointers, terminated by nullptr
template <typename T, typename... Args>
constexpr auto make_reference_array(Args&&... args)
{
    return std::array<T*, sizeof...(args) + 1>{
        (&array_to_ref_decay_t<Args>(std::forward<Args>(args)))...,
        nullptr,
    };
}

/// @brief Creates an iterable view of a nullptr terminated array.
/// @tparam T: the referenced type
template <typename T, typename TView = T*>
class reference_array_view
{
  public:
    class iterator
    {
      public:
        using iterator_category = std::input_iterator_tag;
        using difference_type = std::ptrdiff_t;
        using value_type = TView;
        using reference = TView;
        using pointer = void; // no operator->, the elements are produced by value

        constexpr iterator() = default;
        constexpr explicit iterator(T* const* data)
            : ptr_(data)
        {}
        constexpr iterator& operator++()
        {
            ptr_++;
            return *this;
        }
        constexpr iterator operator++(int)
        {
            iterator retval = *this;
            ++(*this);
            return retval;
        }
        constexpr TView operator*() const { return (*ptr_ != nullptr) ? TView(*ptr_) : TView{}; }
        constexpr bool operator==(std::default_sentinel_t /*sentinel*/) const
        {
            return (*ptr_ == nullptr);
        }
        constexpr bool operator==([[maybe_unused]] const iterator& rhs) const = default;

        friend std::ostream& operator<<(std::ostream& os, const iterator& it)
        {
            os << std::hex << std::bit_cast<std::uintptr_t>(it.ptr_) << std::dec << "\n";
            return os;
        }

      private:
        T* const* ptr_{};
    };

    using const_pointer = const T*;
    using const_reference = const T&;
    using pointer = T*;
    using reference = T&;

    template <std::size_t SIZE>
    // NOLINTNEXTLINE(*-explicit-constructor)
    constexpr reference_array_view(const std::array<T*, SIZE>& arr)
        : data_(arr.data())
    {}
    constexpr reference_array_view()
        : data_(EMPTY_VIEW)
    {}
    [[nodiscard]] constexpr auto begin() const { return iterator(data_); }
    [[nodiscard]] constexpr std::default_sentinel_t end() const { return std::default_sentinel; }
    [[nodiscard]] constexpr std::size_t size() const
    {
        pointer const* ptr = data_;
        for (; *ptr != nullptr; ++ptr)
        {
        }
        return static_cast<std::size_t>(std::distance(data_, ptr));
    }
    [[nodiscard]] constexpr bool empty() const { return *data_ == nullptr; }
    constexpr TView operator[](std::size_t n) const
    {
        auto it = begin();
        for (; (it != end()) and (n > 0); ++it, --n)
        {
        }
        return *it;
    }

  private:
    static constexpr T* const EMPTY_VIEW[1]{nullptr}; // the terminator of the empty view
    pointer const* data_;
};
} // namespace c2usb
