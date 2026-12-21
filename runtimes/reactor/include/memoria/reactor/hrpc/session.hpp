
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

#include <memoria/hrpc/hrpc_impl_session.hpp>

#include <memoria/reactor/hrpc/call.hpp>
#include <memoria/reactor/hrpc/context.hpp>


#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>

#include <chrono>
#include <vector>

namespace memoria::reactor::hrpc {

// An object from the calling thread's pool of T: the sessions, providers and
// servers of the transports are made this way.
template <typename T, typename... Args>
PoolSharedPtr<T> make_pooled(Args&&... args)
{
    static thread_local auto pool = boost::make_local_shared<pool::SimpleObjectPool<T>>();
    return pool->allocate_shared(std::forward<Args>(args)...);
}

// A server's stop() (st::Server::stop()): drains each session (drain(), each
// in a fiber of its own), waits until all have closed themselves or `drain`
// has passed, then terminates those still open (terminate(): no message that
// could wait for a peer that stopped reading). Runs on the sessions' thread.
void drain_sessions(const std::vector<PoolSharedPtr<st::Session>>& sessions, std::chrono::milliseconds drain);

class ReactorHRPCSession:
    public st::HRPCSessionImpl,
    public pool::enable_shared_from_this<ReactorHRPCSession> {

    using Base = HRPCSessionImpl;

    fibers::mutex mutex_;
    fibers::condition_variable ngt_cvar_;
    fibers::condition_variable event_cvar_;

public:
    ReactorHRPCSession(
        st::EndpointRepositoryImplPtr endpoints,
        st::MessageProviderPtr message_provider,
        ProtocolConfig config,
        SessionSide session_side
    ):
        Base(endpoints, message_provider, config, session_side)
    {

    }

    void wait_for_negotiation() override {
        std::unique_lock<fibers::mutex> lock(mutex_);
        ngt_cvar_.wait(lock, [this](){
            return negotiated_ || is_closed();
        });
    }

    void notify_negotiated() override {
        ngt_cvar_.notify_all();
    }

    void wait_for_event(const std::function<bool()>& ready) override {
        std::unique_lock<fibers::mutex> lock(mutex_);
        event_cvar_.wait(lock, [&](){
            return ready() || is_closed();
        });
    }

    void notify_event() override {
        event_cvar_.notify_all();
    }

    void run_async(std::function<void()> fn) override {
        fibers::fiber(fn).detach();
    }

    st::SessionImplPtr self() override {
        return this->shared_from_this();
    }

    st::ContextImplPtr make_context(CallID call_id, const EndpointID& endpoint_id, Request rq) override;

    st::CallImplPtr create_call(
            CallID call_id,
            Request request,
            st::CallCompletionFn completion_fn
    ) override;
};

}

