// Copyright 2026 Victor Smirnov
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

// The strings and numerics' digits a statement makes while it runs: a Value is a
// view of them.

#pragma once

#include <deque>
#include <string>
#include <string_view>

namespace memoria::sql {

// Strings made while a statement runs (a concatenation, a cast's text).
class TextPool {
public:
    std::string_view keep(std::string s)
    {
        return std::string_view(texts_.emplace_back(std::move(s)));
    }
    void clear() noexcept { texts_.clear(); }
    size_t size() const noexcept { return texts_.size(); }

private:
    std::deque<std::string> texts_;
};

}
