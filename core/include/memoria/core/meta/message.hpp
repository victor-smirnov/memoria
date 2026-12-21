// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

// Messages computed at compile time, for static_assert:
//
//     static_assert(I < N, meta::message("meta::at: index ", I,
//                                        " is out of range for a list of ", N, " types"));
//
// A message is a fixed buffer with data() and size(), which is what C++26
// accepts as a static_assert message. It does not need reflection, so the
// headers that use it stay readable by libclang (MBT) and clangd. The same
// functions run at run time; tests/unit/meta_test.cpp checks them there.

#include <cstddef>
#include <cstdint>
#include <concepts>
#include <string_view>
#include <type_traits>

namespace memoria::meta {

class Message {
public:
    static constexpr size_t capacity = 512;

private:
    char buf_[capacity]{};
    size_t size_{};

public:
    constexpr Message() = default;

    // Text that does not fit is cut at the capacity.
    constexpr Message& append(std::string_view text)
    {
        for (char ch : text) {
            if (size_ == capacity) {
                break;
            }
            buf_[size_++] = ch;
        }
        return *this;
    }

    constexpr Message& append(char ch) {
        return append(std::string_view(&ch, 1));
    }

    constexpr Message& append(bool value) {
        return append(value ? std::string_view("true") : std::string_view("false"));
    }

    template <std::unsigned_integral T>
    constexpr Message& append(T value)
    {
        char digits[24]{};
        size_t n = 0;
        do {
            digits[n++] = static_cast<char>('0' + value % 10);
            value /= 10;
        }
        while (value != 0);

        while (n > 0) {
            append(digits[--n]);
        }
        return *this;
    }

    template <std::signed_integral T>
    constexpr Message& append(T value)
    {
        using U = std::make_unsigned_t<T>;
        if (value < 0) {
            append('-');
            // Two's complement: the magnitude of the smallest value fits in U.
            return append(static_cast<U>(U{0} - static_cast<U>(value)));
        }
        return append(static_cast<U>(value));
    }

    constexpr const char* data() const { return buf_; }
    constexpr size_t size() const { return size_; }
    constexpr std::string_view view() const { return std::string_view(buf_, size_); }
};

namespace detail {

template <typename T>
constexpr void append_part(Message& msg, const T& part)
{
    if constexpr (std::is_integral_v<T>) {
        msg.append(part);
    }
    else if constexpr (std::is_enum_v<T>) {
        msg.append(static_cast<std::underlying_type_t<T>>(part));
    }
    else {
        msg.append(std::string_view(part));
    }
}

}

// Joins the parts: strings (anything a string_view is made from), integers,
// enums (as their numbers), chars and bools.
template <typename... Parts>
constexpr Message message(const Parts&... parts)
{
    Message msg;
    (detail::append_part(msg, parts), ...);
    return msg;
}

}
