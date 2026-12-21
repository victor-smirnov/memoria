
// Copyright 2014-2025 Victor Smirnov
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
#include <memoria/core/meta/list.hpp>

#include <memoria/core/tools/generic_error.hpp>

#include <tuple>

namespace memoria {
namespace bt {

// Dispatches a function to groups of packed structs of a node, one group
// after the other; GroupList is a TypeList of IntLists of flat indexes, as
// factory::Paths<Layout>::LeafStreamRanges and BranchStreamRanges give.
template <typename Dispatcher, typename GroupList, int32_t GroupIdx = 0> struct GroupDispatcher;

template <
    typename Dispatcher,
    typename Group,
    typename... Tail,
    int32_t GroupIdx
>
struct GroupDispatcher<Dispatcher, TypeList<Group, Tail...>, GroupIdx>
{
    template <typename Allocator, typename Fn, typename... Args>
    static void dispatchGroups(Allocator* allocator, Fn&& fn, Args&&... args)
    {
        using SubgroupDispatcher = typename Dispatcher::template SubsetDispatcher<Group, GroupIdx>;

        SubgroupDispatcher::dispatchAll(allocator, std::forward<Fn>(fn), std::forward<Args>(args)...);

        return GroupDispatcher<Dispatcher, TypeList<Tail...>, GroupIdx + 1>::dispatchGroups(
                allocator,
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }


    template <typename State, typename Allocator, typename Fn, typename... Args>
    static void dispatchGroups(State&& state, Allocator* allocator, Fn&& fn, Args&&... args)
    {
        using SubgroupDispatcher = typename Dispatcher::template SubsetDispatcher<Group, GroupIdx>;

        SubgroupDispatcher(state).dispatchAll(allocator, std::forward<Fn>(fn), std::forward<Args>(args)...);

        return GroupDispatcher<Dispatcher, TypeList<Tail...>, GroupIdx + 1>::dispatchGroups(
                std::forward<State>(state),
                allocator,
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }


    template <typename Fn, typename... Args>
    static void dispatchGroupsStatic(Fn&& fn, Args&&... args)
    {
        using SubgroupDispatcher = typename Dispatcher::template SubsetDispatcher<Group, GroupIdx>;

        SubgroupDispatcher::dispatchAllStatic(std::forward<Fn>(fn), std::forward<Args>(args)...);

        return GroupDispatcher<Dispatcher, TypeList<Tail...>, GroupIdx + 1>::dispatchGroupsStatic(
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }


    template <int32_t GroupIdx_, typename Allocator, typename Fn, typename... Args>
    static void dispatchGroup(Allocator* allocator, Fn&& fn, Args&&... args)
    {
        using TargetGroup = meta::at<GroupIdx_, TypeList<Group, Tail...>>;

        using SubgroupDispatcher = typename Dispatcher::template SubsetDispatcher<TargetGroup, GroupIdx_>;

        return SubgroupDispatcher::dispatchAll(allocator, std::forward<Fn>(fn), std::forward<Args>(args)...);
    }

    template <typename State, int32_t GroupIdx_, typename Allocator, typename Fn, typename... Args>
    static void dispatchGroup(State&& state, Allocator* allocator, Fn&& fn, Args&&... args)
    {
        using TargetGroup = meta::at<GroupIdx_, TypeList<Group, Tail...>>;

        using SubgroupDispatcher = typename Dispatcher::template SubsetDispatcher<TargetGroup, GroupIdx_>;

        return SubgroupDispatcher(state).dispatchAll(allocator, std::forward<Fn>(fn), std::forward<Args>(args)...);
    }

    template <int32_t GroupIdx_, typename Fn, typename... Args>
    static void dispatchGroupStatic(Fn&& fn, Args&&... args)
    {
        using TargetGroup = meta::at<GroupIdx_, TypeList<Group, Tail...>>;

        using SubgroupDispatcher = typename Dispatcher::template SubsetDispatcher<TargetGroup, GroupIdx_>;

        return SubgroupDispatcher::dispatchAllStatic(std::forward<Fn>(fn), std::forward<Args>(args)...);
    }
};


template <
    typename Dispatcher,
    int32_t GroupIdx
>
struct GroupDispatcher<Dispatcher, TypeList<>, GroupIdx>
{
    template <typename Allocator, typename Fn, typename... Args>
    static void dispatchGroups(Allocator* allocator, Fn&& fn, Args&&... args)  {
    }

    template <typename State, typename Allocator, typename Fn, typename... Args>
    static void dispatchGroups(State&&, Allocator* allocator, Fn&& fn, Args&&... args)  {
    }


    template <typename Fn, typename... Args>
    static void dispatchGroupsStatic(Fn&& fn, Args&&... args)  {
    }
};




}}
