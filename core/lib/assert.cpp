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

#include <memoria/core/tools/assert.hpp>

#include <string_view>

namespace memoria {

namespace detail_ {
thread_local constinit bool assertions_throw_ = false;
}

namespace {

// `path` relative to the Memoria source root, when it is under it.
std::string source_relative(const char* path) {
    std::string_view p = path ? path : "";
#ifdef MEMORIA_SRC
    std::string_view root = MMA_TOSTRING(MEMORIA_SRC);
    if (!root.empty() && p.starts_with(root)) {
        p.remove_prefix(root.size());
        while (p.starts_with('/')) p.remove_prefix(1);
    }
#endif
    return std::string(p);
}

}

AssertionFailure::AssertionFailure(
    const char* file, int line, const char* function,
    std::string expression, std::string message,
    std::stacktrace trace
):
    file_(source_relative(file)),
    line_(line),
    function_(function ? function : ""),
    expression_(std::move(expression)),
    message_(std::move(message)),
    trace_(std::move(trace))
{
    what_ = message_;
    if (!file_.empty()) {
        what_ += " at ";
        what_ += file_;
        what_ += ':';
        what_ += std::to_string(line_);
    }
}

void assertion_failed(
    const char* file, int line, const char* function,
    const char* expression, const U8String& message
) {
    if (assertions_throw()) {
        throw AssertionFailure(file, line, function, expression, message.to_std_string(),
                               std::stacktrace::current(1));
    }

    // The terminating mode, as MEMORIA_ASSERT always did: the failure is the
    // current exception when std::terminate() runs, so a terminate handler
    // (tests-rr's saves the test's state) can report it.
    try {
        throw Exception()
            << WhatInfo(message)
            << Traced(std::stacktrace::current(1))
            << ::boost::throw_function(function)
            << ::boost::throw_file(file)
            << ::boost::throw_line(line);
    }
    catch (MemoriaThrowable& th) {
        th.dump(std::cout);
        std::terminate();
    }
}

void terminate(const char* msg) {
    if (assertions_throw()) {
        throw AssertionFailure(nullptr, 0, nullptr, "terminate()", msg ? msg : "",
                               std::stacktrace::current(1));
    }
    std::cout << msg << std::endl;
    std::terminate();
}

}
