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

#include <memoria/tests/runner/process.hpp>

#include <memoria/fibers/future.hpp>

#include <memory>
#include <thread>

namespace memoria::tests {

Process::Process(U8String path, const std::vector<U8String>& args):
    path_(path)
{
    for (const auto& arg: args) {
        args_.emplace_back(arg.to_std_string());
    }
}



void Process::run()
{
    std::weak_ptr<Process> wself = this->shared_from_this();

    // Set by the watcher thread; wakes this fiber through its scheduler.
    auto exited = std::make_shared<fibers::promise<void>>();
    fibers::future<void> exit_future = exited->get_future();

    std::thread th([exited, wself, this]{

        std::thread pout_reader;
        std::thread perr_reader;

        if (process_output_handler_)
        {
            // A raw thread: an error terminates, as an exception did here.
            child_ = value_or_terminate(ChildProcess::spawn(
                path_.to_std_string(),
                args_,
                SpawnOptions{.std_out = stdio::Pipe{}, .std_err = stdio::Pipe{}}
            ));

            auto pump = [wself](auto read_fn, bool is_stdout) {
                return std::thread([wself, read_fn, is_stdout]{
                    char buf[4096];
                    auto proc = wself.lock();

                    while (std::size_t res = read_fn(*proc, buf)) {
                        proc->process_output_handler_(U8StringView(buf, res), is_stdout);
                    }
                });
            };

            pout_reader = pump([](Process& p, std::span<char> b){ return value_or_terminate(p.child_.read_stdout(b)); }, true);
            perr_reader = pump([](Process& p, std::span<char> b){ return value_or_terminate(p.child_.read_stderr(b)); }, false);
        }
        else {
            child_ = value_or_terminate(ChildProcess::spawn(
                path_.to_std_string(),
                args_,
                SpawnOptions{.std_out = stdio::Null{}, .std_err = stdio::Null{}}
            ));
        }

        ExitStatus status = value_or_terminate(child_.wait());

        if (status.is_exited()) {
            println("Normal exit, status: {}", status.exit_code());
        }
        else {
            println("Killed by signal {}", status.signal());
        }

        if (pout_reader.joinable()) {
            pout_reader.join();
        }

        if (perr_reader.joinable()) {
            perr_reader.join();
        }

        exited->set_value();
    });

    th.detach();

    value_or_terminate(exit_future.get());   // the watcher thread sets a value, never an error
}

}
