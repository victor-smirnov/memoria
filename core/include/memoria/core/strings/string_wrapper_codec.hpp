
// Copyright 2016 Victor Smirnov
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
#include <memoria/core/memory/ptr_cast.hpp>

#include "string_wrapper.hpp"


namespace memoria {

template<typename T> class ValueCodec;


template<>
class ValueCodec<StringWrapper> {
public:
    using BufferType    = uint8_t;
    using T             = BufferType;
    using V             = StringWrapper;
    using CharT         = typename V::CharT;

    using ValuePtr      = ValuePtrT1<BufferType>;

    ValueCodec<int64_t> size_codec_;

    static const int32_t BitsPerOffset  = 16;
    static const int32_t ElementSize    = 8; // In bits;

    ValuePtr describe(const T* buffer, size_t idx)
    {
        return ValuePtr(buffer + idx, length(buffer, idx, -1ull));
    }

    // `limit` is the end of the buffer (one past its last byte): an encoding
    // that does not fit before it has length 0 and decodes to nothing (M-R20:
    // the limit was ignored, truncated input was read past its end).
    size_t length(const T* buffer, size_t idx, size_t limit) const
    {
        const size_t header = size_codec_.length(buffer, idx, limit);
        if (header == 0) {
            return 0;
        }
        int64_t len;
        size_codec_.decode(buffer, len, idx);
        if (len < 0 || static_cast<uint64_t>(len) > limit - idx - header) {
            return 0;
        }
        return header + static_cast<size_t>(len);
    }

    size_t length(const V& value) const
    {
        auto len = value.size();
        return size_codec_.length(len) + len;
    }

    size_t decode(const T* buffer, V& value, size_t idx, size_t limit) const
    {
        if (length(buffer, idx, limit) == 0) {
            return 0;
        }
        return decode(buffer, value, idx);
    }

    size_t decode(const T* buffer, V& value, size_t idx) const
    {
        int64_t len0 = 0;
        size_t pos = idx;
        pos += size_codec_.decode(buffer, len0, idx);

        size_t len = len0;

        V tmp(ptr_cast<const CharT>(buffer + pos), len);

        pos += len;

        value.swap(tmp);

        return pos - idx;
    }

    size_t encode(T* buffer, const ValuePtr& value, size_t idx) const
    {
        copy(value.addr(), 0, buffer, idx, value.length());
        return value.length();
    }


    size_t encode(T* buffer, const V& value, size_t idx, size_t limit) const
    {
        return encode(buffer, value, idx);
    }

    size_t encode(T* buffer, const V& value, size_t idx) const
    {
        size_t pos = idx;
        pos += size_codec_.encode(buffer, value.size(), pos);

        size_t len = value.size();

        for (size_t c = 0; c < len; c++)
        {
            buffer[pos++] = value[c];
        }

        return pos - idx;
    }

    void move(T* buffer, size_t from, size_t to, size_t size) const
    {
        CopyBuffer(buffer + from, buffer + to, size);
    }

    void copy(const T* src, size_t from, T* tgt, size_t to, size_t size) const
    {
        CopyBuffer(src + from, tgt + to, size);
    }
};


}
