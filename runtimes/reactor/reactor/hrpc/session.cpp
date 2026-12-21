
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
    // Each drain in a fiber of its own: its SESSION_DRAIN may wait for a
    // peer that stopped reading, up to the write timeout or for ever (M-R20,
    // M-R6's open item: one such peer held the others' drains and the
    // deadline). A session whose drain can't be sent is closed below.
    for (auto& session: sessions) {
        fibers::fiber([session] { (void)session->drain(); }).detach();
    }
    auto open = [&] {
        for (auto& session: sessions) {
            if (!session->is_closed()) {
                return true;
            }
        }
        return false;
    };
    // Saturated: a drain of milliseconds::max() ("until done") overflowed
    // and closed every session at once (M-R6).
    auto until = fibers::detail::deadline_after(drain);
    while (open() && std::chrono::steady_clock::now() < until) {
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(5));
    }
    // Past the deadline: closed without a SESSION_CLOSE, which could wait
    // as the drain did. The peer sees the transport end.
    for (auto& session: sessions) {
        if (!session->is_closed()) {
            session->terminate("the server stopped: its drain deadline passed");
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
