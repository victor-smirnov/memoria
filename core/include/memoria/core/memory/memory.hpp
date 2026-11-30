
// Copyright 2017 Victor Smirnov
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

#include <memoria/core/memory/smart_ptrs.hpp>

#include <memoria/core/tools/generic_error.hpp>
#include <memoria/core/memory/object_pool.hpp>

#include <memory>

namespace memoria {

template <typename T>
using IterSharedPtr = pool::SharedPtr<T>;

template <typename T>
using IterSharedFromThis = pool::enable_shared_from_this<T>;

template <typename T>
using PoolSharedPtr = pool::SharedPtr<T>;

template <typename T>
using PoolUniquePtr = pool::UniquePtr<T>;

template <typename T>
using PoolSharedFromThis = pool::enable_shared_from_this<T>;

template <typename T>
using CtrSharedPtr = pool::SharedPtr<T>;

template <typename T>
using CtrSharedFromThis = PoolSharedFromThis<T>;

template <typename T, typename... Args>
auto ctr_make_shared(Args&&... args) {
    return MakeLocalShared<T>(std::forward<Args>(args)...);
}


template <typename T>
using SnpSharedPtr = SharedPtr<T>;

template <typename T>
using SnpWeakPtr   = WeakPtr<T>;

template <typename T>
using SnpSharedFromThis = EnableSharedFromThis<T>;


template <typename T, typename... Args>
auto snp_make_shared(Args&&... args)
{
    return MakeLocalShared<T>(std::forward<Args>(args)...);
}




template <typename T>
using AllocSharedPtr = SharedPtr<T>;

template <typename T>
using AllocSharedFromThis = EnableSharedFromThis<T>;

template <typename T, typename... Args>
auto alloc_make_shared(Args&&... args) {
    return MakeLocalShared<T>(std::forward<Args>(args)...);
}


template <typename T, typename TT>
auto memoria_static_pointer_cast(const std::shared_ptr<TT>& ptr)
{
    return std::static_pointer_cast<T>(ptr);
}


template <typename T, typename TT>
auto memoria_static_pointer_cast(const LocalSharedPtr<TT>& ptr)
{
    return StaticPointerCast<T>(ptr);
}

template <typename T, typename TT>
auto memoria_static_pointer_cast(const SharedPtr<TT>& ptr)
{
    return StaticPointerCast<T>(ptr);
}

template <typename T, typename TT>
auto memoria_dynamic_pointer_cast(const std::shared_ptr<TT>& ptr)
{
    return std::dynamic_pointer_cast<T>(ptr);
}


template <typename T, typename TT>
auto memoria_dynamic_pointer_cast(const LocalSharedPtr<TT>& ptr)
{
    return DynamicPointerCast<T>(ptr);
}

template <typename T, typename TT>
auto memoria_dynamic_pointer_cast(const SharedPtr<TT>& ptr)
{
    return DynamicPointerCast<T>(ptr);
}


namespace detail_ {

template <typename T>
struct UnPtrH: std::type_identity<T> {};

template <typename T>
struct UnPtrH<std::shared_ptr<T>>: std::type_identity<T> {};

template <typename T, typename Delete>
struct UnPtrH<std::unique_ptr<T, Delete>>: std::type_identity<T> {};

template <typename T>
struct UnPtrH<boost::shared_ptr<T>>: std::type_identity<T> {};

}

template <typename T>
using UnPtr = typename detail_::UnPtrH<T>::type;


}
