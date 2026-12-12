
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
#include <memoria/core/tools/bitmap.hpp>

#include <boost/multiprecision/cpp_int.hpp>

namespace memoria {

template <typename> class ValueCodec;

namespace mp = boost::multiprecision;

// (M-R20: the specialization took `unsigned` bit counts where Boost's
// backend takes std::size_t, so it matched no cpp_int at all.)
//
// The encoding (M-R20: the old one wrote one length byte for up to 256
// magnitude bytes, so 2^2047 decoded as 0, and length() read a 4-byte length
// in another byte order than decode()):
//
//   header h < 126           the value h (0..125)
//   126 <= h < 252           the value -(h - 125) (-1..-126)
//   252 / 253, n, n bytes    a positive / negative magnitude of n <= 255 bytes
//   254 / 255, n (4 bytes),  a positive / negative magnitude of n bytes
//   n bytes
//
// Magnitudes and the 4-byte length are little-endian. `limit` is the end of
// the buffer: an encoding that does not fit before it has length 0 and
// decodes to nothing.
template <
        std::size_t MinDigits,
        std::size_t MaxDigits,
        mp::cpp_integer_type SignType,
        mp::cpp_int_check_type Checked,
        class Allocator,
        mp::expression_template_option ExpressionTemplates
>
class ValueCodec<mp::number<mp::cpp_int_backend<MinDigits, MaxDigits, SignType, Checked, Allocator>, ExpressionTemplates>> {
public:
    using BufferType    = uint8_t;
    using T             = BufferType;
    using V             = mp::number<mp::cpp_int_backend<MinDigits, MaxDigits, SignType, Checked, Allocator>, ExpressionTemplates>;

    using ValuePtr      = ValuePtrT1<BufferType>;

    static const int32_t BitsPerOffset  = 16;
    static const int32_t ElementSize    = 8; // In bits;

    ValuePtr describe(const T* buffer, size_t idx)
    {
        return ValuePtr(buffer + idx, length(buffer, idx, -1ull));
    }

    size_t length(const T* buffer, size_t idx, size_t limit = -1ull) const
    {
        if (idx >= limit) {
            return 0;
        }
        const auto head = buffer[idx];
        size_t n;
        if (head < 252u) {
            n = 1;
        }
        else if (head < 254u) {
            if (limit - idx < 2) {
                return 0;
            }
            n = 2 + size_t(buffer[idx + 1]);
        }
        else {
            if (limit - idx < 5) {
                return 0;
            }
            n = 5 + size_t(read_u32(buffer, idx + 1));
        }
        return n <= limit - idx ? n : 0;
    }

    size_t length(const V& value) const
    {
        if (value >= 0 && value < 126) {
            return 1;
        }
        if (value < 0 && value > -127) {
            return 1;
        }
        const size_t n = magnitude_bytes(value);
        return n <= 255 ? 2 + n : 5 + n;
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
        const auto head = buffer[idx];
        if (head < 126u) {
            value = static_cast<unsigned>(head);
            return 1;
        }
        if (head < 252u) {
            value = -static_cast<int>(head - 125u);
            return 1;
        }
        size_t header, n;
        if (head < 254u) {
            header = 2;
            n = buffer[idx + 1];
        }
        else {
            header = 5;
            n = read_u32(buffer, idx + 1);
        }
        value = 0;
        if (n > 0) {
            mp::import_bits(value, buffer + idx + header, buffer + idx + header + n, 8, false);
        }
        if (head == 253u || head == 255u) {
            value = -value;
        }
        return header + n;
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
        if (value >= 0 && value < 126) {
            buffer[idx] = static_cast<T>(value.template convert_to<unsigned>());
            return 1;
        }
        if (value < 0 && value > -127) {
            buffer[idx] = static_cast<T>(125 + (-value).template convert_to<unsigned>());
            return 1;
        }
        const bool negative = value < 0;
        const V magnitude = negative ? V(-value) : value;
        const size_t n = magnitude_bytes(magnitude);
        const size_t header = n <= 255 ? 2 : 5;
        if (header == 2) {
            buffer[idx] = negative ? 253u : 252u;
            buffer[idx + 1] = static_cast<T>(n);
        }
        else {
            buffer[idx] = negative ? 255u : 254u;
            for (size_t c = 0; c < 4; c++) {
                buffer[idx + 1 + c] = static_cast<T>(n >> (c * 8));
            }
        }
        auto end = mp::export_bits(magnitude, buffer + idx + header, 8, false);
        (void)end;
        return header + n;
    }

    void move(T* buffer, size_t from, size_t to, size_t size) const
    {
        CopyBuffer(buffer + from, buffer + to, size);
    }

    void copy(const T* src, size_t from, T* tgt, size_t to, size_t size) const
    {
        CopyBuffer(src + from, tgt + to, size);
    }

private:
    static size_t read_u32(const T* buffer, size_t idx)
    {
        size_t len = 0;
        for (size_t c = 0; c < 4; c++) {
            len |= size_t(buffer[idx + c]) << (c * 8);
        }
        return len;
    }

    // The bytes of |value|'s magnitude, 1 for 0.
    static size_t magnitude_bytes(const V& value)
    {
        const V m = value < 0 ? V(-value) : value;
        if (m == 0) {
            return 1;
        }
        return (mp::msb(m) / 8) + 1;
    }
};

}
