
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

#include <memoria/hrpc/hrpc_impl_output_channel.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>


namespace memoria::reactor::hrpc {

using namespace memoria::hrpc;

class ReactorHRPCOutputChannel final: public st::HRPCOutputChannelImpl {

    using Base = st::HRPCOutputChannelImpl;

    fibers::mutex mutex_;
    fibers::condition_variable flow_control_;

public:
    ReactorHRPCOutputChannel(
        const st::SessionImplPtr& session,
        CallID call_id, ChannelCode code,
        bool call_side
    ):
        Base(session, call_id, code, call_side)
    {}

    // Waits while the window is used up and the channel is open. A credit
    // or a close wakes it.
    void wait_for_lease() override {
        std::unique_lock<fibers::mutex> lock(mutex_);
        flow_control_.wait(lock, [&](){
            return !window_closed() || closed_;
        });
    }

    void notify_lease_ready() override {
        flow_control_.notify_all();
    }
};

}
