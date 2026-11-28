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

// TEMPORARY: Writ/C++ results as exceptions, for the layers that still throw
// (ADR 0062 R11; docs/error-model.md). A converted layer returns the Writ
// error as it is, in its Expected. writ_ok() and writ_failed() are counted by
// scripts/throw_census.py with the other adapters (error_adapters.hpp).

#include <memoria/core/error_adapters.hpp>

#include <logos/core/expected.hpp>

#include <string_view>
#include <utility>

namespace memoria {

[[noreturn]] inline void writ_failed(const char* what, std::string_view msg) {
    throw_error(make_error(ErrorCode::INTERNAL, "Writ failure in {}: {}", what, msg));
}

[[noreturn]] inline void writ_failed(const char* what) {
    throw_error(make_error(ErrorCode::INTERNAL, "Writ failure in {}", what));
}

template <typename T>
T writ_ok(logos::expected<T>&& r, const char* what) {
    if (!r) [[unlikely]] {
        throw_error(with_context(std::move(r.error()), "Writ failure in {}", what));
    }
    return std::move(*r);
}

inline void writ_ok(logos::expected<void>&& r, const char* what) {
    if (!r) [[unlikely]] {
        throw_error(with_context(std::move(r.error()), "Writ failure in {}", what));
    }
}

}
