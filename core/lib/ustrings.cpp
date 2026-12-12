
// Copyright 2018 Victor Smirnov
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

#include <memoria/core/strings/string.hpp>

#include <limits>

namespace memoria {

U8String U16String::to_u8() const
{
    return U8String(*this);
}

U32String U16String::to_u32() const
{
    return U32String(*this);
}

UWString U16String::to_uwstring() const {
    return UWString(*this);
}



U16String U32String::to_u16() const
{
    return U16String(*this);
}

U8String U32String::to_u8() const
{
    return U8String(U16String(*this));
}

UWString U32String::to_uwstring() const
{
    return UWString(U16String(*this));
}



U16String U8String::to_u16() const
{
    return U16String(*this);
}


U32String U8String::to_u32() const
{
    return U32String(U16String(*this));
}


UWString U8String::to_uwstring() const
{
    return UWString(U16String(*this));
}


U8String UWString::to_u8() const
{
    return U8String(U16String(*this));
}

U16String UWString::to_u16() const
{
    return U16String(*this);
}

U32String UWString::to_u32() const
{
    return U32String(U16String(*this));
}




namespace {

// The conversions between the encodings (M-R20, M-R2's open item: they took
// the source as NUL-terminated, so an embedded NUL ended it, and panicked on
// an ill-formed sequence). The source is its whole content; an ill-formed
// sequence reads as U+FFFD, as in a lossy decoding.
constexpr UChar32 REPLACEMENT = 0xFFFD;

int32_t icu_length(size_t size)
{
    if (size > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        panic("a string of {} code units is past ICU's {}", size, std::numeric_limits<int32_t>::max());
    }
    return static_cast<int32_t>(size);
}

// fn(dest, capacity, length*, error*): preflight, then the conversion.
template <typename Content, typename Fn>
void convert_into(Content& content, Fn&& fn)
{
    UErrorCode code = U_ZERO_ERROR;
    int32_t length{};
    fn(nullptr, 0, &length, &code);
    if (code != U_BUFFER_OVERFLOW_ERROR) {
        icu_assert_ok(code);
    }
    content.assign(static_cast<size_t>(length), 0);
    code = U_ZERO_ERROR;
    // +1: the terminator ICU writes goes to the string's own.
    fn(content.data(), length + 1, nullptr, &code);
    icu_assert_ok(code);
}

}

void detail::utf8_to_utf16(std::u16string& out, const char* data, size_t size)
{
    convert_into(out, [&](char16_t* dest, int32_t cap, int32_t* len, UErrorCode* code) {
        u_strFromUTF8WithSub(castChars(dest), cap, len, data, icu_length(size), REPLACEMENT, nullptr, code);
    });
}

U16String::U16String(const U8String& other)
{
    detail::utf8_to_utf16(content_, other.content_.data(), other.content_.size());
}

U16String::U16String(const U32String& other)
{
    convert_into(content_, [&](char16_t* dest, int32_t cap, int32_t* len, UErrorCode* code) {
        u_strFromUTF32WithSub(castChars(dest), cap, len, castChars(other.content_.data()),
                              icu_length(other.content_.size()), REPLACEMENT, nullptr, code);
    });
}

U16String::U16String(const UWString& other)
{
    convert_into(content_, [&](char16_t* dest, int32_t cap, int32_t* len, UErrorCode* code) {
        if constexpr (sizeof(wchar_t) == sizeof(UChar32)) {
            u_strFromUTF32WithSub(castChars(dest), cap, len, reinterpret_cast<const UChar32*>(other.content_.data()),
                                  icu_length(other.content_.size()), REPLACEMENT, nullptr, code);
        }
        else {
            u_strFromWCS(castChars(dest), cap, len, castChars(other.content_.data()),
                         icu_length(other.content_.size()), code);
        }
    });
}

U8String::U8String(const U16String& other)
{
    convert_into(content_, [&](char* dest, int32_t cap, int32_t* len, UErrorCode* code) {
        u_strToUTF8WithSub(dest, cap, len, castChars(other.content_.data()),
                           icu_length(other.content_.size()), REPLACEMENT, nullptr, code);
    });
}

U32String::U32String(const U16String& other)
{
    convert_into(content_, [&](char32_t* dest, int32_t cap, int32_t* len, UErrorCode* code) {
        u_strToUTF32WithSub(castChars(dest), cap, len, castChars(other.content_.data()),
                            icu_length(other.content_.size()), REPLACEMENT, nullptr, code);
    });
}

UWString::UWString(const U16String& other)
{
    convert_into(content_, [&](wchar_t* dest, int32_t cap, int32_t* len, UErrorCode* code) {
        if constexpr (sizeof(wchar_t) == sizeof(UChar32)) {
            u_strToUTF32WithSub(reinterpret_cast<UChar32*>(dest), cap, len, castChars(other.content_.data()),
                                icu_length(other.content_.size()), REPLACEMENT, nullptr, code);
        }
        else {
            u_strToWCS(castChars(dest), cap, len, castChars(other.content_.data()),
                       icu_length(other.content_.size()), code);
        }
    });
}

}
