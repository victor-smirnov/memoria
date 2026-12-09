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

// Memoria's error values (docs/error-model.md).
//
// A recoverable failure is an Expected<T>; its error is a logos::Err, one word
// that is either a scalar code (Writ/C++ returns those) or a pointer to a heap
// ErrObj. Memoria's own errors are ErrorInfo objects: a code, a message, the
// error that caused this one, where it was made, and in builds without NDEBUG
// the stack at that point.
//
//   Expected<Block*> load(BlockID id) {
//       LOGOS_TRY(auto bytes, read_block(id));
//       if (bytes.size() < sizeof(BlockHeader)) {
//           return make_error(ErrorCode::CORRUPT_DATA, "block {} has size {}", id, bytes.size());
//       }
//       ...
//   }
//
//   MEMORIA_TRY_CONTEXT(auto block, load(id), "while opening snapshot {}", snp_id);
//
// Programming errors are not errors here: they terminate (MEMORIA_ASSERT,
// memoria::panic()). Out of memory terminates too.

#include <logos/core/err.hpp>
#include <logos/core/expected.hpp>

#include <fmt/format.h>

#include <cstdint>
#include <expected>
#include <source_location>
#include <stacktrace>
#include <cerrno>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace memoria {

using Error = logos::Err;

template <typename T>
using Expected = logos::expected<T, Error>;


// What kind of failure an error is: callers branch on it without parsing text.
enum class ErrorCategory: uint8_t {
    INTERNAL         = 0,   // a failure with no better category, or a foreign error object
    IO               = 1,   // the OS or a device failed: open, read, write, sync
    CORRUPT_DATA     = 2,   // data read from a store or a file failed validation
    OUT_OF_SPACE     = 3,   // a store, a file or a bounded buffer is full
    INVALID_ARGUMENT = 4,   // an argument at an API boundary is malformed
    NOT_FOUND        = 5,   // a container, snapshot, type or file does not exist
    CONFLICT         = 6,   // the operation conflicts with the state (writer already active)
    UNSUPPORTED      = 7,   // valid, but this build or this object does not do it
    EXCEPTION        = 8,   // a legacy exception caught at a boundary (temporary)
};

// Memoria's scalar error codes: the range 0x0100'0000 ... 0x0100'FFFF of the
// logos::Err code space (Logos keeps 0x0000'0000 ... 0x00FF'FFFF for itself).
// A code is MEMORIA_ERROR_BASE | category << 8 | index; index 0 is the
// category's generic code.
inline constexpr uint64_t MEMORIA_ERROR_BASE = 0x0100'0000;

namespace detail {
constexpr uint64_t error_code_of(ErrorCategory c, uint64_t index) noexcept {
    return MEMORIA_ERROR_BASE | (static_cast<uint64_t>(c) << 8) | index;
}
}

enum class ErrorCode: uint64_t {
    INTERNAL         = detail::error_code_of(ErrorCategory::INTERNAL, 0),

    IO               = detail::error_code_of(ErrorCategory::IO, 0),
    END_OF_FILE      = detail::error_code_of(ErrorCategory::IO, 1),
    // TLS failed: a handshake the peer or this side rejected (verification,
    // ALPN, protocol version), a protocol error, an alert from the peer.
    TLS              = detail::error_code_of(ErrorCategory::IO, 2),

    CORRUPT_DATA     = detail::error_code_of(ErrorCategory::CORRUPT_DATA, 0),

    OUT_OF_SPACE     = detail::error_code_of(ErrorCategory::OUT_OF_SPACE, 0),

    INVALID_ARGUMENT = detail::error_code_of(ErrorCategory::INVALID_ARGUMENT, 0),
    PARSE_ERROR      = detail::error_code_of(ErrorCategory::INVALID_ARGUMENT, 1),

    NOT_FOUND        = detail::error_code_of(ErrorCategory::NOT_FOUND, 0),

    CONFLICT         = detail::error_code_of(ErrorCategory::CONFLICT, 0),
    // The session, channel or connection the operation needs is closed (by
    // this side, by the peer, or because the transport failed).
    CLOSED           = detail::error_code_of(ErrorCategory::CONFLICT, 1),
    // The peer did not do the operation and may be asked again, here or
    // elsewhere: an HRPC call that arrived while its server drains.
    REFUSED          = detail::error_code_of(ErrorCategory::CONFLICT, 2),

    UNSUPPORTED      = detail::error_code_of(ErrorCategory::UNSUPPORTED, 0),

    EXCEPTION        = detail::error_code_of(ErrorCategory::EXCEPTION, 0),
};

constexpr bool is_memoria_code(uint64_t code) noexcept {
    return (code & ~uint64_t{0xFFFF}) == MEMORIA_ERROR_BASE;
}

constexpr ErrorCategory category_of(ErrorCode code) noexcept {
    return static_cast<ErrorCategory>((static_cast<uint64_t>(code) >> 8) & 0xFF);
}

std::string_view to_string(ErrorCategory category) noexcept;
std::string_view to_string(ErrorCode code) noexcept;


// Memoria's heap error object.
class ErrorInfo final: public logos::ErrObj {
    ErrorCode code_;
    std::string message_;
    Error cause_;
    std::source_location location_;
    std::stacktrace stacktrace_;   // empty in NDEBUG builds

public:
    ErrorInfo(ErrorCode code, std::string message, const std::source_location& location, Error cause = {});
    ~ErrorInfo() noexcept override;

    std::string_view message() const noexcept override { return message_; }

    ErrorCode code() const noexcept { return code_; }
    ErrorCategory category() const noexcept { return category_of(code_); }

    // The error this one wraps; empty when this is the first in the chain.
    const Error& cause() const noexcept { return cause_; }
    void set_cause(Error&& cause) noexcept { cause_ = std::move(cause); }

    const std::source_location& location() const noexcept { return location_; }

    // The stack where the error was made; empty in NDEBUG builds.
    const std::stacktrace& stacktrace() const noexcept { return stacktrace_; }
};


// The format string of make_error() and friends, with the place it was written.
template <typename... Args>
struct ErrorFormat {
    fmt::format_string<Args...> fmt;
    std::source_location location;

    template <typename S>
        requires std::is_convertible_v<const S&, fmt::string_view>
    consteval ErrorFormat(const S& s, std::source_location loc = std::source_location::current()):
        fmt(s), location(loc)
    {}
};


// An error on its way out of a function: converts to any Expected<T> (it is a
// std::unexpected<Error>) and to an Error.
class [[nodiscard]] Unexpected: public std::unexpected<Error> {
public:
    explicit Unexpected(Error&& error) noexcept:
        std::unexpected<Error>(std::move(error))
    {}

    // Makes `cause` the cause of this error. Only for an error that make_error()
    // created; it replaces a cause set before.
    Unexpected caused_by(Error&& cause) && noexcept;

    operator Error() && noexcept {
        return std::move(error());
    }
};


namespace detail {

[[gnu::cold, gnu::noinline]]
Error new_error(ErrorCode code, std::string&& message, const std::source_location& location, Error&& cause) noexcept;

[[gnu::cold, gnu::noinline]]
Error new_context(Error&& cause, std::string&& message, const std::source_location& location) noexcept;

[[noreturn, gnu::cold, gnu::noinline]]
void panic(std::string&& message, const std::source_location& location);

// strerror(), thread-safe.
std::string errno_text(int errno_value);

}


// A new error with a formatted message. The source location is the call's.
template <typename... Args>
[[gnu::cold]] Unexpected make_error(ErrorCode code, ErrorFormat<std::type_identity_t<Args>...> format, Args&&... args)
{
    return Unexpected(detail::new_error(
        code, fmt::format(format.fmt, std::forward<Args>(args)...), format.location, Error{}
    ));
}

// A failed system call: ErrorCode::IO, the formatted message, ": " and the
// text of `errno_value`. Read errno into a variable right after the call, as
// formatting may change it:
//   int err = errno;
//   return make_io_error(err, "can't bind socket to {}:{}", address, port);
template <typename... Args>
[[gnu::cold]] Unexpected make_io_error(int errno_value, ErrorFormat<std::type_identity_t<Args>...> format, Args&&... args)
{
    std::string message = fmt::format(format.fmt, std::forward<Args>(args)...);
    message += ": ";
    message += detail::errno_text(errno_value);
    // No room on the medium is OUT_OF_SPACE, not a failed device.
    const ErrorCode code = errno_value == ENOSPC || errno_value == EDQUOT ? ErrorCode::OUT_OF_SPACE : ErrorCode::IO;
    return Unexpected(detail::new_error(code, std::move(message), format.location, Error{}));
}

// Wraps `cause` in one more level of the chain. The new error has the cause's
// code, so a caller branching on the code sees the original kind.
template <typename... Args>
[[gnu::cold]] Unexpected with_context(Error&& cause, ErrorFormat<std::type_identity_t<Args>...> format, Args&&... args)
{
    return Unexpected(detail::new_context(
        std::move(cause), fmt::format(format.fmt, std::forward<Args>(args)...), format.location
    ));
}


// The Memoria code of an error. A Writ/C++ scalar error and a foreign error
// object get the generic code of their category.
ErrorCode error_code(const Error& error) noexcept;
ErrorCategory error_category(const Error& error) noexcept;

// The ErrorInfo, when the error is one of Memoria's heap errors.
const ErrorInfo* error_info(const Error& error) noexcept;

// The next error in the chain, or nullptr.
const Error* error_cause(const Error& error) noexcept;

// The last error in the chain: the one that started it.
const Error& root_cause(const Error& error) noexcept;

// True if this error or any error it wraps has this code.
bool has_error_code(const Error& error, ErrorCode code) noexcept;

// One line: every message of the chain, outermost first, joined by ": ".
std::string to_string(const Error& error);

// Several lines: code, message and location of each error in the chain, and
// the stack of the innermost error that has one.
std::string describe(const Error& error);


// Programming errors terminate. panic() formats a message and terminates with
// it (through memoria::terminate(), so a test can see the message).
template <typename... Args>
[[noreturn]] void panic(ErrorFormat<std::type_identity_t<Args>...> format, Args&&... args)
{
    detail::panic(fmt::format(format.fmt, std::forward<Args>(args)...), format.location);
}

// The value, or terminate with the error's chain. For call sites where an
// error is a programming error (a C++ type name that Writ cannot parse); not a
// way to ignore errors.
template <typename T>
T value_or_terminate(std::expected<T, Error>&& result,
                     std::source_location location = std::source_location::current())
{
    if (!result) [[unlikely]] {
        detail::panic(describe(result.error()), location);
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*result);
    }
}

}


// Like LOGOS_TRY / LOGOS_TRY_VOID, adding one level to the error's chain:
//   MEMORIA_TRY_CONTEXT(auto block, load(id), "while loading block {}", id);
//   MEMORIA_TRY_VOID_CONTEXT(flush(), "while committing snapshot {}", snp_id);
// The same rules as LOGOS_TRY: one per line, braces around if/else bodies.
#define MEMORIA_TRY_CONTEXT(decl, expr, ...)                                        \
    auto LOGOS_PP_CAT(_memoria_r_, __LINE__) = (expr);                              \
    if (!LOGOS_PP_CAT(_memoria_r_, __LINE__)) [[unlikely]]                          \
        return ::memoria::with_context(                                             \
            std::move(LOGOS_PP_CAT(_memoria_r_, __LINE__).error()), __VA_ARGS__);   \
    decl = std::move(*LOGOS_PP_CAT(_memoria_r_, __LINE__))

#define MEMORIA_TRY_VOID_CONTEXT(expr, ...)                                         \
    auto LOGOS_PP_CAT(_memoria_rv_, __LINE__) = (expr);                             \
    if (!LOGOS_PP_CAT(_memoria_rv_, __LINE__)) [[unlikely]]                         \
        return ::memoria::with_context(                                             \
            std::move(LOGOS_PP_CAT(_memoria_rv_, __LINE__).error()), __VA_ARGS__)


// "{}" prints the one-line chain (memoria::to_string).
template <>
struct fmt::formatter<logos::Err>: fmt::formatter<std::string_view> {
    template <typename FormatContext>
    auto format(const logos::Err& error, FormatContext& ctx) const {
        return fmt::formatter<std::string_view>::format(memoria::to_string(error), ctx);
    }
};
