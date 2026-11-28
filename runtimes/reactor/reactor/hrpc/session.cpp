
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

#include <memoria/reactor/hrpc/session.hpp>
#include <memoria/reactor/hrpc/context.hpp>
#include <memoria/reactor/hrpc/call.hpp>

namespace memoria::reactor::hrpc {

void drain_sessions(const std::vector<PoolSharedPtr<st::Session>>& sessions, std::chrono::milliseconds drain)
{
    for (auto& session: sessions) {
        // A session whose drain can't be sent is closed below.
        (void)session->drain();
    }
    auto open = [&] {
        for (auto& session: sessions) {
            if (!session->is_closed()) {
                return true;
            }
        }
        return false;
    };
    auto until = std::chrono::steady_clock::now() + drain;
    while (open() && std::chrono::steady_clock::now() < until) {
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(5));
    }
    for (auto& session: sessions) {
        if (!session->is_closed()) {
            (void)session->close();
        }
    }
}

st::ContextImplPtr ReactorHRPCSession::make_context(CallID call_id, const EndpointID& endpoint_id, Request rq)
{
    static thread_local auto pool
            = boost::make_local_shared<
                pool::SimpleObjectPool<ReactorHRPCContext>
            >();

    auto ptr = pool->allocate_shared(this->shared_from_this(), call_id, endpoint_id, rq);
    ptr->post_create();
    return ptr;
}

st::CallImplPtr ReactorHRPCSession::create_call(
        CallID call_id,
        Request request,
        st::CallCompletionFn completion_fn
) {
    static thread_local auto pool
            = boost::make_local_shared<
                pool::SimpleObjectPool<ReactorHRPCCall>
            >();

    auto ptr = pool->allocate_shared(this->shared_from_this(), call_id, request, completion_fn);
    ptr->post_create();
    return ptr;
}


}
