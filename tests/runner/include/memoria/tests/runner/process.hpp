// Copyright 2023 Victor Smirnov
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

#include <memoria/core/strings/format.hpp>

#include <memoria/core/tools/child_process.hpp>

#include <vector>
#include <functional>

namespace memoria::tests {

enum class ProcessStatus {
    NORMAL, CRASHED, TERMINATED, OTHER
};

class Process: public std::enable_shared_from_this<Process> {
    ChildProcess child_;
    U8String path_;
    std::vector<std::string> args_;

    std::function<void(std::error_code)> on_start_error_;
    std::function<void()> on_start_success_;

    std::function<void (U8StringView span, bool)> process_output_handler_;

public:

    Process(U8String path, const std::vector<U8String>& args);

    void set_output_handler(std::function<void (U8StringView span, bool)> fn) {
        process_output_handler_ = fn;
    }

    // Runs the process to completion. The calling fiber blocks; the process
    // is watched by a separate thread.
    void run();
    void kill();
};

}
