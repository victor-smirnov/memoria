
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

#pragma once

#include <memoria/core/types.hpp>

#include <memoria/core/integer/accumulator_common.hpp>



#include <ostream>

namespace memoria {

template <>
struct UnsignedAccumulator<64> {
    using ValueT = uint64_t;

    ValueT value_;

    UnsignedAccumulator() noexcept : value_()  {}
    UnsignedAccumulator(ValueT vv) noexcept : value_(vv)  {}

    bool operator<(const UnsignedAccumulator& other) const {
        return value_ < other.value_;
    }

    bool operator<=(const UnsignedAccumulator& other) const {
        return value_ <= other.value_;
    }

    bool operator>(const UnsignedAccumulator& other) const {
        return value_ > other.value_;
    }

    bool operator>=(const UnsignedAccumulator& other) const {
        return value_ >= other.value_;
    }

    bool operator!=(const UnsignedAccumulator& other) const {
        return value_ != other.value_;
    }

    bool operator==(const UnsignedAccumulator& other) const {
        return value_ == other.value_;
    }

    UnsignedAccumulator& operator+=(const UnsignedAccumulator& other) {
        value_ += other.value_;
        return *this;
    }

    UnsignedAccumulator& operator+=(ValueT other) {
        value_ += other;
        return *this;
    }

    UnsignedAccumulator& operator-=(const UnsignedAccumulator& other) {
        value_ -= other.value_;
        return *this;
    }

    UnsignedAccumulator& operator-=(ValueT other) {
        value_ -= other;
        return *this;
    }

    // Prefix: the new value; postfix: the old one (M-R2: swapped).
    UnsignedAccumulator& operator++() {
        value_ += 1;
        return *this;
    }

    UnsignedAccumulator operator++(int) {
        ValueT tmp = value_;
        value_++;
        return UnsignedAccumulator{tmp};
    }

    UnsignedAccumulator& operator--() {
        value_ -= 1;
        return *this;
    }

    UnsignedAccumulator operator--(int) {
        ValueT tmp = value_;
        value_--;
        return UnsignedAccumulator{tmp};
    }

    UnsignedAccumulator operator+(const UnsignedAccumulator& other) const {
        return UnsignedAccumulator{value_ + other.value_};
    }

    UnsignedAccumulator operator-(const UnsignedAccumulator& other) const {
        return UnsignedAccumulator{value_ - other.value_};
    }

    UnsignedAccumulator& operator=(const UnsignedAccumulator& other) {
        this->value_ = other.value_;
        return *this;
    }

    UnsignedAccumulator& operator=(const ValueT& other) {
        this->value_ = other;
        return *this;
    }

    operator ValueT() const noexcept {
        return value_;
    }

    operator bool() const noexcept {
        return value_;
    }
};


static inline std::ostream& operator<<(std::ostream& out, const UnsignedAccumulator<64>& other) {
    out << other.value_;
    return out;
}

}
