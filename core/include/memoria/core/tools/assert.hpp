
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

#include <memoria/core/types.hpp>
#include <memoria/core/exceptions/exceptions.hpp>
#include <memoria/core/strings/string.hpp>
#include <memoria/core/strings/format.hpp>
#include <exception>
#include <iostream>
#include <stacktrace>
#include <string>

namespace memoria {

template <bool Value> class STATIC_ASSERT_FAILURE;
template <> class STATIC_ASSERT_FAILURE <true> {};

// What a failed MEMORIA_ASSERT (and memoria::terminate()) does depends on the
// thread's assertion mode. By default it prints the failure and calls
// std::terminate(), with the failure as the current exception, so tests and
// production stop at the first broken invariant and tests-rr saves a dump.
//
// Inside an AssertionScope the failure throws AssertionFailure instead. The
// introspection layer (Datascope) enters one around every call it makes into a
// store or a container, so a broken invariant in a corrupt store becomes an
// error value of the query instead of the end of the process.
//
// Limits: the mode is per thread, and a fiber that switches inside a scope
// carries it to whatever runs next on that thread. An AssertionFailure that
// leaves a noexcept function still terminates. Container code was written for
// the terminating mode and does not clean up on the way out: after an
// AssertionFailure the container (and, for writes, the snapshot) is in an
// unknown state, and only read-only code should go on using it.
class AssertionFailure: public std::exception {
public:
    AssertionFailure(
        const char* file, int line, const char* function,
        std::string expression, std::string message,
        std::stacktrace trace
    );

    const char* what() const noexcept override { return what_.c_str(); }

    // The source path relative to the Memoria source root, when it is under it.
    const std::string& file() const noexcept { return file_; }
    int line() const noexcept { return line_; }
    const std::string& function() const noexcept { return function_; }
    // The asserted expression as written ("pos < size").
    const std::string& expression() const noexcept { return expression_; }
    // The failure message ("ASSERT FAILURE: pos < size Values: 7 7").
    const std::string& message() const noexcept { return message_; }
    const std::stacktrace& trace() const noexcept { return trace_; }

private:
    std::string file_;
    int line_;
    std::string function_;
    std::string expression_;
    std::string message_;
    std::stacktrace trace_;
    std::string what_;   // "<message> at <file>:<line>"
};

namespace detail_ {
// constinit: no dynamic initialization, so no TLS init call. Without it, GCC
// 16.2 with -fsanitize=null reports a store to a null pointer on every access
// from another TU (the address check reuses the flags of the test for the
// weak TLS init function).
extern thread_local constinit bool assertions_throw_;
}

// True inside an AssertionScope on this thread.
inline bool assertions_throw() noexcept {
    return detail_::assertions_throw_;
}

// RAII: while alive, failed assertions on this thread throw AssertionFailure.
// Scopes nest; the destructor restores the mode it found.
class AssertionScope {
    bool previous_;
public:
    AssertionScope() noexcept: previous_(detail_::assertions_throw_) {
        detail_::assertions_throw_ = true;
    }
    ~AssertionScope() noexcept {
        detail_::assertions_throw_ = previous_;
    }
    AssertionScope(const AssertionScope&) = delete;
    AssertionScope& operator=(const AssertionScope&) = delete;
};

// The failure path of MEMORIA_ASSERT, out of line, so the passing path is the
// comparison alone. Terminates or throws AssertionFailure, by the mode.
[[noreturn]] void assertion_failed(
    const char* file, int line, const char* function,
    const char* expression, const U8String& message
);

}


#define MEMORIA_STATIC_ASSERT(B) \
    enum { MMA_JOIN(MEMORIA_V1_STATIC_ASSERT_, __LINE__) = sizeof(STATIC_ASSERT_FAILURE<(bool)(B)>)}


#ifndef MEMORIA_V1_NO_ASSERTS

#define MEMORIA_ASSERT(Left, Operation, Right)                                                       \
        do {if (!(Left Operation Right)) [[unlikely]] {                                                     \
            ::memoria::assertion_failed(__FILE__, __LINE__, BOOST_CURRENT_FUNCTION,                         \
                #Left " " #Operation " " #Right,                                                            \
                ::memoria::format_u8("ASSERT FAILURE: {} {} {} Values: {} {}",                              \
                    #Left, #Operation, #Right, Left, Right));                                               \
        }} while(0)

#define MEMORIA_V1_WARNING(Left, Operation, Right)                                                      \
        if ((Left Operation Right)) {                                                                   \
            std::cout<<"WARNING: "                                                                      \
                    <<#Left<<" "<<#Operation<<" "<<#Right<<" Values: "<<Left<<" "<<Right                \
                    <<" at "<<MA_SRC                                                                    \
                    <<std::endl;                                                                        \
        }


#define MEMORIA_V1_ASSERT_TRUE(Arg0)                                                                    \
        if (!(Arg0)) {                                                                                  \
            MMA_THROW(::memoria::Exception()) << ::memoria::WhatInfo(::memoria::format_u8("ASSERT TRUE FAILURE: {}", #Arg0));        \
        }


#define MEMORIA_V1_ASSERT_FALSE(Arg0)                                                                   \
        if ((Arg0)) {                                                                                   \
            MMA_THROW(::memoria::Exception()) << ::memoria::WhatInfo(::memoria::format_u8("ASSERT FALSE FAILURE: {}", #Arg0));       \
        }


#define MEMORIA_V1_ASSERT_EXPR(Expr, Msg)                                                               \
        if (!(Expr)) {                                                                                  \
            MMA_THROW(::memoria::Exception()) << ::memoria::WhatInfo(format_u8("ASSERT FAILURE: {} {}", #Expr, #Msg));   \
        }


#define MEMORIA_V1_ASSERT_NOT_NULL(Operand)                                                             \
        if (!Operand) {                                                                                 \
            MMA_THROW(::memoria::Exception()) << ::memoria::WhatInfo(::memoria::format_u8("ASSERT FAILURE: {} must not be NULL", #Operand));\
        }

#define MEMORIA_V1_ASSERT_NOT_EMPTY(Operand)                                                            \
        if (Operand.is_null()) {                                                                        \
            MMA_THROW(::memoria::Exception()) << ::memoria::WhatInfo(format_u8("ASSERT FAILURE: {} must not be 0", #Operand));\
        }


#define MEMORIA_V1_INVALID_STREAM(Idx) \
    MMA_THROW(::memoria::Exception()) << ::memoria::WhatInfo(format_u8("Invalid Stream: {}", Idx))

#define MEMORIA_V1_ASSERT_ALIGN(MemExpr, Align)                                                         \
        if (::memoria::value_cast<std::ptrdiff_t>(MemExpr) % Align != 0) {                                                \
            MMA_THROW(::memoria::Exception()) << ::memoria::WhatInfo(format_u8("ASSERT FAILURE: \"{}\" is not properly aligned ({})", #MemExpr, Align)); \
        }

#else

#define MEMORIA_ASSERT(Left, Operation, Right)
#define MEMORIA_V1_ASSERT_EXPR(Expr, Msg)
#define MEMORIA_V1_ASSERT_NOT_NULL(Operand)
#define MEMORIA_V1_ASSERT_TRUE(Arg0)
#define MEMORIA_V1_INVALID_STREAM(Idx)
#define MEMORIA_V1_ASSERT_NOT_EMPTY(Operand)
#define MEMORIA_V1_ASSERT_ALIGN(MemExpr, Align)

#endif

