
// Copyright 2011 Victor Smirnov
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

#include <memoria/core/types.hpp>
#include <memoria/core/error.hpp>
#include <memoria/core/strings/string.hpp>
#include <memoria/core/tools/dump.hpp>

#include <string>
#include <sstream>

namespace memoria {


U8String trimString(U8StringRef str);
bool isEmpty(U8StringRef str);
bool isEmpty(U8StringRef str, size_t start, size_t end, U8StringRef sep);
bool isEndsWith(U8StringRef str, U8StringRef end);
bool isStartsWith(U8StringRef str, U8StringRef start);

// FIXME: move it into the string library
template <typename T>
U8String toString(const T& value, bool hex = false)
{
    std::stringstream str;
    if (hex) {
        str << std::hex;  // M-R15: `hex`, the bool, printed "1"
    }

    detail::OutputHelepr<T>::out(str, value);
//    str << value;
    return str.str();
}


static inline U8String toString(const uint8_t value, bool hex = false)
{
    std::stringstream str;
    if (hex) {
        str << std::hex;  // M-R15: `hex`, the bool, printed "1"
    }
    str << (int32_t)value;
    return str.str();
}

static inline U8String toString(const int8_t value, bool hex = false)
{
    std::stringstream str;
    if (hex) {
        str << std::hex;  // M-R15: `hex`, the bool, printed "1"
    }
    str << (int32_t)value;
    return str.str();
}


template <typename T>
struct AsString {
    static U8String convert(const T& value, bool hex = false)
    {
        std::stringstream str;
        if (hex) {
            str << std::hex;  // M-R15: `hex`, the bool, printed "1"
        }
        str << value;
        return str.str();
    }
};

template <>
struct AsString<bool> {
    static U8String convert(const bool& value)
    {
        std::stringstream str;

        if (value)
        {
            str << "True";
        }
        else
        {
            str << "False";
        }

        return str.str();
    }
};

template <>
struct AsString<U8String> {
    static U8String convert(U8StringRef value)
    {
        return value;
    }
};


// Numbers with an optional K, M, G (x1024) or k, m, g (x1000) suffix; the
// floating-point ones without. A malformed text is ErrorCode::PARSE_ERROR.
Expected<long int> ConvertToLongInt(U8StringRef str);
Expected<unsigned long int> ConvertToULongInt(U8StringRef str);
Expected<long long> ConvertToLongLong(U8StringRef str);
Expected<unsigned long long> ConvertToULongLong(U8StringRef str);
Expected<double> ConvertToDouble(U8StringRef str);
Expected<long double> ConvertToLongDouble(U8StringRef str);
Expected<bool> ConvertToBool(U8StringRef str);


}
