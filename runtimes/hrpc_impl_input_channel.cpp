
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

#include <memoria/hrpc/hrpc_impl_input_channel.hpp>
#include <memoria/hrpc/hrpc_impl_session.hpp>

namespace memoria::hrpc::st {

HRPCInputChannelImpl::HRPCInputChannelImpl(
        SessionImplPtr session,
        CallID call_id,
        ChannelCode channel_code,
        bool call_side
):
    session_(session), call_id_(call_id),
    channel_code_(channel_code), closed_(),
    call_side_(call_side)
{}

Expected<void> HRPCInputChannelImpl::receive(Message&& msg, uint64_t size)
{
    uint64_t window = session_->channel_buffer_size();
    uint64_t in_flight = received_bytes_ - reported_bytes_;
    if (session_->channel_windows() && in_flight >= window) [[unlikely]] {
        return make_error(ErrorCode::PARSE_ERROR,
            "HRPC: the peer sent a message of {} bytes with {} bytes in flight, the window is {}",
            size, in_flight, window);
    }

    received_bytes_ += size;
    new_message(std::move(msg), size);
    return {};
}

void HRPCInputChannelImpl::consumed(uint64_t size)
{
    consumed_bytes_ += size;
    session_->channel_consumed(call_id_, channel_code_, side(), size);

    if (!session_->channel_windows()) {
        return;
    }

    // The window is read here, not at construction: a call's channels are
    // made before the session is negotiated.
    uint64_t threshold = std::max<uint64_t>(session_->channel_buffer_size() / 2, 1);
    if (consumed_bytes_ - reported_bytes_ >= threshold) {
        reported_bytes_ = consumed_bytes_;
        // When the credit can't be sent the session has ended, and the
        // channel fails on the next pop.
        (void)session_->send_channel_credit(call_id_, channel_code_, call_side_, consumed_bytes_);
    }
}

PoolSharedPtr<Session> HRPCInputChannelImpl::session() {
    return session_;
}

}
