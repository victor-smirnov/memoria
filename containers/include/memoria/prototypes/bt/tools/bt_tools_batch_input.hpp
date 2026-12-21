
// Copyright 2019-2025 Victor Smirnov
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


namespace memoria {
namespace bt {
template <typename CtrT>
struct CtrBatchInputProviderBase {

    using TreeNodePtr = typename CtrT::Context::nodes::TreeNodePtr;
    using Position    = typename CtrT::Context::layout::Position;

    virtual ~CtrBatchInputProviderBase() noexcept = default;

    virtual bool hasData() = 0;
    virtual Position fill(const TreeNodePtr& leaf, const Position& from) = 0;
};



}}
