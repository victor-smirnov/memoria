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

// TEMPORARY: adapters between Expected and exceptions while Memoria converts
// layer by layer (docs/error-model.md, "Order of conversion").
//
// A layer that still throws calls a converted function through
// value_or_throw(); a converted layer that has to call into code that still
// throws catches at that one boundary with catch_as_error(). Every call is a
// site that goes away when the layer around it is converted;
// scripts/throw_census.py counts them in its `adapter` column.

#include <memoria/core/error.hpp>
#include <memoria/core/exceptions/core.hpp>

#include <exception>
#include <expected>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

namespace memoria {

// The exception that value_or_throw() throws. It is a memoria::Exception, so
// the handlers of not-yet-converted layers (catch (MemoriaThrowable&),
// catch (std::exception&)) see it as before.
class ErrorException: public Exception {
    // Shared: an exception object is copied when it is thrown and caught.
    std::shared_ptr<Error> error_;
    std::string what_;
public:
    explicit ErrorException(Error&& error);

    const char* what() const noexcept override;
    std::string message() const noexcept override;
    void dump(std::ostream& out) const noexcept override;

    // The error; empty after take_error().
    const Error& error() const noexcept { return *error_; }

    // Moves the error out. A second call gets a new error with the same code
    // and the one-line text of the first.
    Error take_error() const noexcept;
};

// Throws ErrorException with `error`.
[[noreturn, gnu::cold, gnu::noinline]]
void throw_error(Error&& error);

// TEMPORARY. The value, or throw the error as ErrorException.
template <typename T>
T value_or_throw(std::expected<T, Error>&& result)
{
    if (!result) [[unlikely]] {
        throw_error(std::move(result.error()));
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*result);
    }
}

// TEMPORARY. An exception as an Error: an ErrorException gives its error back;
// other exceptions become ErrorCode::EXCEPTION (std::system_error:
// ErrorCode::IO) with what() as the message. std::bad_alloc is not converted:
// it is rethrown, and out of memory terminates.
Error error_from_exception(std::exception_ptr ex);

// TEMPORARY. Runs fn(), which may throw, and returns its result as Expected.
template <typename Fn>
auto catch_as_error(Fn&& fn) -> Expected<std::invoke_result_t<Fn>>
{
    using R = std::invoke_result_t<Fn>;
    try {
        if constexpr (std::is_void_v<R>) {
            std::forward<Fn>(fn)();
            return {};
        }
        else {
            return std::forward<Fn>(fn)();
        }
    }
    catch (...) {
        return std::unexpected(error_from_exception(std::current_exception()));
    }
}

}
