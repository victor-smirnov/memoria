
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

#include <memoria/core/error.hpp>
#include <memoria/core/types.hpp>
#include <memoria/core/types/typelist.hpp>

#include <fmt/format.h>

namespace memoria {

template <size_t Idx>
struct ForEachIdx {
    constexpr size_t value() const {
        return Idx;
    }

    constexpr operator size_t() const {
        return Idx;
    }
};


template <size_t Idx, size_t Size>
struct ForEach {

    template <typename Fn, typename... Args>
    static void process(Fn&& fn, Args&&... args){
        if (fn.template process<Idx>(std::forward<Args>(args)...)){
            ForEach<Idx + 1, Size>::process(std::forward<Fn>(fn), std::forward<Args>(args)...);
        }
    }

    template <typename Fn, typename... Args>
    static void process_fn(Fn&& fn, Args&&... args)
    {
        fn(ForEachIdx<Idx>{}, std::forward<Args>(args)...);
        ForEach<Idx + 1, Size>::process_fn(std::forward<Fn>(fn), std::forward<Args>(args)...);
    }

    // Like process_fn, for an fn that returns Expected<void>: stops at the
    // first error and returns it.
    template <typename Fn, typename... Args>
    static Expected<void> process_expected_fn(Fn&& fn, Args&&... args)
    {
        LOGOS_TRY_VOID(fn(ForEachIdx<Idx>{}, std::forward<Args>(args)...));
        return ForEach<Idx + 1, Size>::process_expected_fn(std::forward<Fn>(fn), std::forward<Args>(args)...);
    }
};


template <size_t Idx>
struct ForEach<Idx, Idx> {
    template <typename... Args>
    static void process(Args&&... args){}

    template <typename... Args>
    static void process_fn(Args&&... args){}

    template <typename... Args>
    static Expected<void> process_expected_fn(Args&&... args) {
        return {};
    }
};



}

namespace fmt {

template <size_t Idx>
struct formatter<memoria::ForEachIdx<Idx>> {
    constexpr auto parse(fmt::format_parse_context& ctx) { return ctx.begin(); }

    template <typename FormatContext>
    auto format(const memoria::ForEachIdx<Idx>& d, FormatContext& ctx) const {
        return fmt::format_to(ctx.out(), "{}", d.value());
    }
};

}
