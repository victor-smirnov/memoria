
// Copyright 2012 Victor Smirnov, Ivan Yurchenko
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

#include <memoria/core/tools/optional.hpp>
#include <memoria/core/tools/assert.hpp>
#include <memoria/core/tools/span.hpp>
#include <memoria/core/strings/strings.hpp>

#include <memoria/core/strings/format.hpp>

#include <memoria/core/exceptions/exceptions.hpp>

#include <algorithm>
#include <type_traits>

namespace memoria {
namespace core {


struct EmptyValueFunctor {

    template <typename Value>
    void operator()(Value&) {}
};


struct NullPtrFunctor {

    template <typename Value>
    void operator()(Value& val)
    {
        val = nullptr;
    }
};

template <typename Value, int32_t Size = 16, typename ClearingFunctor = EmptyValueFunctor>
class StaticArray{

    typedef StaticArray<Value, Size, ClearingFunctor> MyType;

    int32_t     size_;
    Value   values_[Size];

public:
    typedef Value Element;

    StaticArray() noexcept: size_(0) {}

    StaticArray(int32_t size) noexcept: size_(size)
    {
        ClearingFunctor functor;
        for (int32_t c = 0; c < Size; c++)
        {
            functor(values_[c]);
        }
    }

    StaticArray(const MyType& other) noexcept
    {
        size_ = other.size_;

        for (int32_t c = 0; c < Size; c++)
        {
            values_[c] = other.values_[c];
        }
    }

    StaticArray(MyType&& other) noexcept
    {
        size_ = other.size_;

        for (int32_t c = 0; c < Size; c++)
        {
            values_[c] = std::move(other.values_[c]);
        }
    }

    MyType& operator=(const MyType& other) noexcept
    {
        size_ = other.size_;

        for (int32_t c = 0; c < size_; c++)
        {
            values_[c] = other.values_[c];
        }

        ClearingFunctor functor;

        for (int32_t c = size_; c < Size; c++)
        {
            functor(values_[c]);
        }

        return *this;
    }

    MyType& operator=(MyType&& other) noexcept
    {
        size_ = other.size_;

        for (int32_t c = 0; c < size_; c++)
        {
            values_[c] = std::move(other.values_[c]);
        }

        ClearingFunctor functor;

        for (int32_t c = size_; c < Size; c++)
        {
            functor(values_[c]);
        }

        return *this;
    }

    const Value& operator[](int32_t idx) const noexcept {
        return values_[idx];
    }

    Value& operator[](int32_t idx) noexcept {
        return values_[idx];
    }

    int32_t getSize() const noexcept {
        return size_;
    }

    int32_t size() const noexcept {
        return size_;
    }

    int32_t capacity() const noexcept {
        return Size - size_;
    }

    void resize(int32_t size) noexcept
    {
        size_ = size;
    }

    static int32_t getMaxSize() noexcept {
        return Size;
    }

    void insert(int32_t idx, const Value& value) noexcept
    {
        MEMORIA_ASSERT(size_, <, Size);
        for (int32_t c = size_; c > idx; c--)
        {
            values_[c] = std::move(values_[c - 1]);
        }

        values_[idx] = value;
        size_++;
    }

    void insert(int32_t idx, Value&& value) noexcept
    {
        MEMORIA_ASSERT(size_, <, Size);
        for (int32_t c = size_; c > idx; c--)
        {
            values_[c] = std::move(values_[c - 1]);
        }

        values_[idx] = std::move(value);
        size_++;
    }

    void append(const Value& value) noexcept
    {
        MEMORIA_ASSERT(size_, <, Size);
        values_[size_++] = value;
    }

    void append(Value&& value) noexcept
    {
        MEMORIA_ASSERT(size_, <, Size);
        values_[size_++] = std::move(value);
    }

    void remove(int32_t idx) noexcept
    {
        // To size_ - 1 (M-R15: a full array read values_[Size]).
        for (int32_t c = idx; c < size_ - 1; c++)
        {
            values_[c] = values_[c + 1];
        }

        ClearingFunctor functor;

        size_--;

        functor(values_[size_]);
    }

    void removeLast() noexcept
    {
        remove(getSize() - 1);
    }

    void clear() noexcept
    {
        ClearingFunctor functor;

        for (int32_t c = 0; c < size_; c++)
        {
            functor(values_[c]);
        }

        size_ = 0;
    }

    Span<Value> span() noexcept {
        return Span<Value>(values_, size_);
    }

    Span<const Value> span() const noexcept {
        return Span<const Value>(values_, size_);
    }
};


template <typename ElementType_, int32_t Indexes_>
class StaticVector
{
    typedef StaticVector<ElementType_, Indexes_> MyType;

    ElementType_ values_[Indexes_ > 0 ? Indexes_ : 1];

    template <typename, int32_t>
    friend class StaticVector;

public:
    typedef ElementType_ ElementType;


    static const int32_t Indexes = Indexes_;

    StaticVector() noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] = ElementType_();
        }
    }

    explicit StaticVector(const ElementType& value) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] = value;
        }
    }


    ElementType get() const noexcept
    {
        check(0);
        return values_[0];
    }

    StaticVector(const MyType& other) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] = other.values_[c];
        }
    }

    StaticVector(MyType&& other) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] = std::move(other.values_[c]);
        }
    }

    static MyType create(int32_t idx, const ElementType& value) noexcept
    {
        check(idx);

        MyType me;

        me[idx] = value;

        return me;
    }

    template <typename T>
    static StaticVector<ElementType, Indexes> create(std::initializer_list<T> list) noexcept
    {
        StaticVector<ElementType, Indexes> vv{};

        T last = T{};

        int32_t idx = 0;
        for (const T& e: list)
        {
            last = vv.values_[idx++] = e;
        }

        for (int32_t c = idx; c < Indexes; c++)
        {
            vv.values_[c] = last;
        }

        return vv;
    }


    const ElementType* values() const noexcept
    {
        return values_;
    }

    ElementType* values() noexcept
    {
        return values_;
    }

    const ElementType& value(int32_t idx) const noexcept
    {
        check(idx);
        return values_[idx];
    }

    ElementType& value(int32_t idx) noexcept
    {
        check(idx);
        return values_[idx];
    }

    const ElementType& operator[](int32_t idx) const noexcept
    {
        check(idx);
        return values_[idx];
    }

    ElementType& operator[](int32_t idx) noexcept
    {
        check(idx);
        return values_[idx];
    }

    void clear() noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] = 0;
        }
    }

    template <typename T, int32_t TIndexes, typename = std::enable_if<TIndexes <= Indexes>>
    MyType& assignUp(const StaticVector<T, TIndexes>& other) noexcept
    {
        int32_t shift = Indexes - TIndexes;

        for (int32_t c = Indexes - 1; c >= shift ; c--)
        {
            values_[c] = other.values_[c - shift];
        }

        return *this;
    }

    template <typename T, int32_t TIndexes, typename = std::enable_if<TIndexes >= Indexes>>
    MyType& assignDown(const StaticVector<T, TIndexes>& other) noexcept
    {
        int32_t shift = TIndexes - Indexes;

        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] = other.values_[c + shift];
        }

        return *this;
    }

    template <typename T, int32_t TIndexes, typename = std::enable_if<TIndexes <= Indexes>>
    MyType& sumUp(const StaticVector<T, TIndexes>& other) noexcept
    {
        int32_t shift = Indexes - TIndexes;

        for (int32_t c = Indexes - 1; c >= shift ; c--)
        {
            values_[c] += other.values_[c - shift];
        }

        return *this;
    }

    template <typename T, int32_t TIndexes, typename = std::enable_if<TIndexes <= Indexes>>
    MyType& sumAt(int32_t idx, const StaticVector<T, TIndexes>& other) noexcept
    {
        for (int32_t c = 0; c < TIndexes; c++)
        {
            values_[c + idx] += other.values_[c];
        }

        return *this;
    }

    bool operator==(const MyType& other) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] != other.values_[c])
            {
                return false;
            }
        }

        return true;
    }

    bool operator!=(const MyType& other) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] != other.values_[c])
            {
                return true;
            }
        }

        return false;
    }

    bool operator<=(const MyType& other) const noexcept
    {
        for (int32_t c = 0, mask = 1; c < Indexes; c++, mask <<= 1)
        {
            bool set = 1;

            if (set && values_[c] > other.values_[c])
            {
                return false;
            }
        }

        return true;
    }

    bool gteAll( const MyType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] < other.values_[c])
            {
                return false;
            }
        }

        return true;
    }

    bool lteAll( const MyType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] > other.values_[c])
            {
                return false;
            }
        }

        return true;
    }


    bool ltAll( const MyType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] >= other.values_[c])
            {
                return false;
            }
        }

        return true;
    }


    bool gteAll(const ElementType& other) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] < other)
            {
                return false;
            }
        }

        return true;
    }

    bool lteAll(const ElementType& other) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] > other)
            {
                return false;
            }
        }

        return true;
    }

    bool ltAny( const MyType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] < other.values_[c])
            {
                return true;
            }
        }

        return false;
    }

    bool ltAny( const ElementType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] < other)
            {
                return true;
            }
        }

        return false;
    }

    bool gtAny( const MyType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] > other.values_[c])
            {
                return true;
            }
        }

        return false;
    }

    bool gtAny( const ElementType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] > other)
            {
                return true;
            }
        }

        return false;
    }

    bool gtAll( const MyType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] <= other[c])
            {
                return false;
            }
        }

        return true;
    }

    bool gtAll( const ElementType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] <= other)
            {
                return false;
            }
        }

        return true;
    }


    bool eqAll( const MyType& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] != other.values_[c])
            {
                return false;
            }
        }

        return true;
    }

    bool eqAll( const ElementType_& other ) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] != other)
            {
                return false;
            }
        }

        return true;
    }

    bool operator>(const MyType& other) const noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (values_[c] <= other.values_[c])
            {
                return false;
            }
        }

        return true;
    }


    MyType& operator=(const MyType& other) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] = other.values_[c];
        }

        return *this;
    }

    MyType& operator=(MyType&& other) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] = std::move(other.values_[c]);
        }

        return *this;
    }

    template <typename Value>
    MyType& operator=(const Value& value) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++) values_[c] = value;
        return *this;
    }

    template <typename Value>
    MyType& operator=(const Optional<Value>& value) noexcept
    {
        if (value) {
            for (int32_t c = 0; c < Indexes; c++) values_[c] = value.get();
        }
        else {
            for (int32_t c = 0; c < Indexes; c++) values_[c] = Value();
        }

        return *this;
    }

    template <typename Value>
    MyType& operator=(const StaticVector<Optional<Value>, Indexes>& value) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            if (value[c]) {
                values_[c] = value[c].get();
            }
            else {
                values_[c] = Value{};
            }
        }

        return *this;
    }


    template <typename Value>
    MyType& operator=(const std::initializer_list<Value>& list) noexcept
    {
        int32_t idx = 0;
        for (Value e: list)
        {
            values_[idx++] = e;

            if (idx >= Indexes)
            {
                break;
            }
        }

        for (int32_t c = idx; c < Indexes; c++) {
            values_[c] = ElementType_();
        }

        return *this;
    }


//    MyType& operator=(const ElementType* keys)
//    {
//        for (int32_t c = 0; c < Indexes; c++)
//        {
//            values_[c] = keys[c];
//        }
//        return *this;
//    }

    MyType& setAll(const ElementType& keys) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] = keys;
        }
        return *this;
    }

    template <typename T>
    MyType& operator+=(const StaticVector<T, Indexes>& other) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] += other.values_[c];
        }

        return *this;
    }

    MyType& operator+=(const ElementType& other) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] += other;
        }

        return *this;
    }

    MyType operator+(const MyType& other) const noexcept
    {
        MyType result = *this;

        for (int32_t c = 0; c < Indexes; c++)
        {
            result.values_[c] += other.values_[c];
        }

        return result;
    }


    MyType operator-(const MyType& other) const noexcept
    {
        MyType result = *this;

        for (int32_t c = 0; c < Indexes; c++)
        {
            result.values_[c] -= other.values_[c];
        }

        return result;
    }

    MyType operator-() const noexcept
    {
        MyType result = *this;

        for (int32_t c = 0; c < Indexes; c++)
        {
            result.values_[c] = -values_[c];
        }

        return result;
    }


    template <typename T>
    MyType& operator-=(const StaticVector<T, Indexes>& other) noexcept
    {
        for (int32_t c = 0; c < Indexes; c++)
        {
            values_[c] -= other.values_[c];
        }

        return *this;
    }

    MyType operator/(const ElementType& divisor) const noexcept
    {
        MyType result = *this;

        for (int32_t c = 0; c < Indexes; c++)
        {
            result.values_[c] = values_[c] / divisor;
        }

        return result;
    }

    uint64_t gtZero() const noexcept
    {
        uint64_t result = 0;

        for (int32_t c = 0; c < Indexes; c++)
        {
            result += (uint64_t(values_[c] > 0)) << c;
        }

        return result;
    }

    ElementType sum() const noexcept
    {
        ElementType value = 0;

        for (const auto& v: values_) {
            value += v;
        }

        return value;
    }

    auto max() const noexcept
    {
        ElementType value = values_[0];

        for (int32_t c = 1; c < Indexes; c++)
        {
            if (values_[c] > value)
            {
                value = values_[c];
            }
        }

        return value;
    }

    auto min() const noexcept
    {
        ElementType value = values_[0];

        for (int32_t c = 1; c < Indexes; c++)
        {
            if (values_[c] < value)
            {
                value = values_[c];
            }
        }

        return value;
    }

    Span<ElementType> span() {
        return Span<ElementType>(values_, Indexes);
    }

    Span<const ElementType> span() const {
        return Span<ElementType>(values_, Indexes);
    }

private:
    static void check(int32_t idx)
    {
//      if (idx < 0 || idx >= Indexes_) {
//          throw BoundsException(MMA_SOURCE, SBuf()<<"Invalid StaticVector index: "<<idx);
//      }
    }
};

template <typename T1, typename T2, int32_t Indexes>
void OptionalAssignmentHelper(StaticVector<Optional<T1>, Indexes>& v1, const StaticVector<T2, Indexes>& v2) noexcept
{
    for (int32_t c = 0; c < Indexes; c++)
    {
        v1[c] = Optional<T1>{v2[c]};
    }
}

template <typename T1, typename T2, int32_t Indexes>
void OptionalAssignmentHelper(StaticVector<T1, Indexes>& v1, const StaticVector<T2, Indexes>& v2) noexcept
{
    for (int32_t c = 0; c < Indexes; c++)
    {
        v1[c] = v2[c];
    }
}


template <typename K, typename... Args>
auto make_sv(Args&&... values) noexcept -> StaticVector<K, sizeof...(Args)> {
    return StaticVector<K, sizeof...(Args)>({values...});
}


template <typename T, typename... Args>
auto MakeStaticVector(Args&&... args) noexcept -> StaticVector<T, sizeof...(Args)>
{
    return StaticVector<T, sizeof...(Args)>(std::forward<Args>(args)...);
}


template <typename Key, int32_t Indexes>
std::ostream& operator<<(std::ostream& out, const core::StaticVector<Key, Indexes>& accum) noexcept
{
    out << "[";

    for (int32_t c = 0; c < Indexes; c++)
    {
        detail::OutputHelepr<Key>::out(out, accum.value(c));

        if (c < Indexes - 1)
        {
            out << ", ";
        }
    }

    out << "]";

    return out;
}


}


}

namespace fmt {

template <typename T, int32_t S>
struct formatter<memoria::core::StaticVector<T, S>> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template <typename FormatContext>
    auto format(const memoria::core::StaticVector<T, S>& vv, FormatContext& ctx) const
    {
        memoria::SBuf sb;
        sb << vv;
        return fmt::format_to(ctx.out(), "{}", sb.str());
    }
};

}
