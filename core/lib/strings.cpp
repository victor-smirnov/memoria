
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




#include <memoria/core/error.hpp>
#include <memoria/core/exceptions/exceptions.hpp>
#include <memoria/core/strings/string.hpp>
#include <memoria/core/strings/format.hpp>

#include <errno.h>
#include <cctype>
#include <cmath>
#include <type_traits>

namespace memoria {

U8StringView trim_string(U8StringView str)
{
    size_t start;
    size_t end;

    for (start = 0; start < str.length(); start++) {
        if (str[start] != ' ') {
            break;
        }
    }

    for (end = str.length(); end > 0; end--) {
        if (str[end - 1] != ' ') {
            break;
        }
    }

    return str.substr(start, end - start);
}


U8String trimString(U8StringRef str)
{
    if (str.length() == 0)
    {
        return "";
    }
    else {
        size_t begin = str.to_std_string().find_first_not_of("\n\r\t ");
        if (begin == StdString::npos)
        {
            return "";
        }
        else {
            size_t end = str.to_std_string().find_last_not_of("\n\r\t ");
            if (end != StdString::npos)
            {
                return str.to_std_string().substr(begin, end - begin + 1);
            }
            else {
                return str.to_std_string().substr(begin, str.length() - begin);
            }
        }
    }
}

bool isEndsWith(U8StringRef str, U8StringRef end) {
    if (end.length() > str.length())
    {
        return false;
    }
    else {
        uint32_t l0 = str.length();
        uint32_t l1 = end.length();
        for (unsigned c = 0; c < end.length(); c++)
        {
            if (str[l0 - l1 + c] != end[c])
            {
                return false;
            }
        }
        return true;
    }
}

bool isStartsWith(U8StringRef str, U8StringRef start) {
    if (start.length() > str.length())
    {
        return false;
    }
    else {
        for (unsigned c = 0; c < start.length(); c++)
        {
            if (str[c] != start[c])
            {
                return false;
            }
        }
        return true;
    }
}

bool isEmpty(U8StringRef str) {
    return str.to_std_string().find_first_not_of("\r\n\t ") == StdString::npos;
}

bool isEmpty(U8StringRef str, size_t start, size_t end, U8StringRef sep)
{
    if (end == StdString::npos) end = str.length();

    if (start != StdString::npos && start < str.length() && start < end)
    {
        size_t idx = str.to_std_string().find_first_not_of((sep+"\t ").data(), start);

        if (idx != StdString::npos)
        {
            return idx >= end;
        }
        else {
            return true;
        }
    }
    else {
        return true;
    }
}

bool isEmpty(StdStringRef str, size_t start, size_t end, StdStringRef sep)
{
    if (end == StdString::npos) end = str.length();

    if (start != StdString::npos && start < str.length() && start < end)
    {
        size_t idx = str.find_first_not_of((sep+"\t ").data(), start);

        if (idx != StdString::npos)
        {
            return idx >= end;
        }
        else {
            return true;
        }
    }
    else {
        return true;
    }
}






namespace {

Expected<int32_t> value_multiplier(const char* chars, const char* ptr)
{
    switch (*ptr) {
        case 0:   return 1;
        case 'K': return 1024;
        case 'M': return 1024*1024;
        case 'G': return 1024*1024*1024;
        case 'k': return 1000;
        case 'm': return 1000*1000;
        case 'g': return 1000*1000*1000;
        default:  return make_error(ErrorCode::PARSE_ERROR, "invalid number format: {}", chars);
    }
}

Expected<void> check_end(const char* chars, const char* ptr)
{
    if (*ptr != 0) {
        return make_error(ErrorCode::PARSE_ERROR, "invalid number format: {}", chars);
    }
    return {};
}

// A number, then one multiplier letter or nothing: no empty number, no
// trailing text, no value out of T's range, no sign for an unsigned T
// (M-R2: "12Kx", "", "K", "-1" as unsigned and out-of-range values passed).
template <typename T, typename Fn>
Expected<T> convert_integer(U8StringRef str, Fn&& strto)
{
    const char* chars = str.data();
    const char* digits = chars;
    // As strtoul() skips (M-R15: "\n-1" passed as unsigned).
    while (std::isspace(static_cast<unsigned char>(*digits))) {
        digits++;
    }
    if (std::is_unsigned_v<T> && *digits == '-') {
        return make_error(ErrorCode::PARSE_ERROR, "invalid number format: {}", chars);
    }

    char* endptr;
    errno = 0;
    T value = strto(chars, &endptr, 0);
    if (endptr == chars || !(*endptr == 0 || endptr[1] == 0)) {
        return make_error(ErrorCode::PARSE_ERROR, "invalid number format: {}", chars);
    }
    if (errno == ERANGE) {
        return make_error(ErrorCode::PARSE_ERROR, "number out of range: {}", chars);
    }
    LOGOS_TRY(int32_t multiplier, value_multiplier(chars, endptr));
    T result;
    if (__builtin_mul_overflow(value, static_cast<T>(multiplier), &result)) {
        return make_error(ErrorCode::PARSE_ERROR, "number out of range: {}", chars);
    }
    return result;
}

template <typename T, typename Fn>
Expected<T> convert_float(U8StringRef str, Fn&& strto)
{
    const char* chars = str.data();
    char* endptr;
    errno = 0;
    T value = strto(chars, &endptr);
    if (endptr == chars) {
        return make_error(ErrorCode::PARSE_ERROR, "invalid number format: {}", chars);
    }
    LOGOS_TRY_VOID(check_end(chars, endptr));
    if (errno == ERANGE && (value == HUGE_VAL || value == -HUGE_VAL)) {
        return make_error(ErrorCode::PARSE_ERROR, "number out of range: {}", chars);
    }
    return value;
}

}


Expected<long int> ConvertToLongInt(U8StringRef str) {
    return convert_integer<long int>(str, strtol);
}

Expected<unsigned long int> ConvertToULongInt(U8StringRef str) {
    return convert_integer<unsigned long int>(str, strtoul);
}

Expected<long long> ConvertToLongLong(U8StringRef str) {
    return convert_integer<long long>(str, strtoll);
}

Expected<unsigned long long> ConvertToULongLong(U8StringRef str) {
    return convert_integer<unsigned long long>(str, strtoull);
}

Expected<double> ConvertToDouble(U8StringRef str) {
    return convert_float<double>(str, strtod);
}

Expected<long double> ConvertToLongDouble(U8StringRef str) {
    return convert_float<long double>(str, strtold);   // M-R2: was strtod
}

Expected<bool> ConvertToBool(U8StringRef str)
{
    if (str == "true" || str == "True" || str == "Yes" || str == "yes" || str == "1") {
        return true;
    }
    else if (str == "false" || str == "False" || str == "No" || str == "no" || str == "0") {
        return false;
    }
    return make_error(ErrorCode::PARSE_ERROR, "invalid boolean format: {}", str);
}

}
