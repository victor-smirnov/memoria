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

// TEMPORARY: the throwing error of the layers that still throw
// (docs/error-model.md, "Order of conversion").
//
//   MEMORIA_MAKE_GENERIC_ERROR("block {} is missing", id).do_throw();
//
// do_throw() throws ErrorException (core/error_adapters.hpp) with an
// ErrorCode::INTERNAL error, so a converted layer that catches it at a boundary
// gets the error back with catch_as_error(). Every .do_throw() is a site of the
// census `generic` column; it goes when its layer is converted.
//
// This replaces the throwing half of Memoria's earlier Result<T>, which is
// deleted.

#include <memoria/core/error_adapters.hpp>
#include <memoria/core/strings/format.hpp>

#include <source_location>
#include <string>
#include <utility>

namespace memoria {
namespace detail {

class GenericError {
    std::string message_;
    std::source_location location_;
public:
    GenericError(std::string message, const std::source_location& location) noexcept:
        message_(std::move(message)), location_(location)
    {}

    // Throws ErrorException with this error.
    [[noreturn, gnu::cold, gnu::noinline]] void do_throw();
};

template <typename... Args>
GenericError make_generic_error_at(const std::source_location& location, const char* fmt, Args&&... args)
{
    return GenericError(format_u8(fmt, std::forward<Args>(args)...).to_std_string(), location);
}

}

// TEMPORARY. The location is this function's; MEMORIA_MAKE_GENERIC_ERROR
// records the caller's.
template <typename... Args>
detail::GenericError make_generic_error(const char* fmt, Args&&... args)
{
    return detail::make_generic_error_at(std::source_location::current(), fmt, std::forward<Args>(args)...);
}

}

#define MEMORIA_MAKE_GENERIC_ERROR(FMT, ...) \
    ::memoria::detail::make_generic_error_at(std::source_location::current(), FMT, ##__VA_ARGS__)
