
// Copyright 2021 Victor Smirnov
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

#include <memoria/core/strings/string.hpp>
#include <memoria/core/strings/format.hpp>
#include <memoria/core/tools/generic_error.hpp>

#include <functional>

namespace memoria {

enum class CheckSeverity {
    ERROR
};

// A structure check reports a message; it was a Hermes document holding
// that one string (ADR 0062 R11e).
using CheckResultConsumerFn = std::function<void (CheckSeverity, const U8String&)>;

struct NullCheckResultConsumer {
    void operator()(CheckSeverity, const U8String&) {}
};


}
