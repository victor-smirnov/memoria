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

#include <memoria/hrpc/hrpc_impl_session.hpp>
#include <memoria/hrpc/hrpc_impl_output_channel.hpp>


namespace memoria::hrpc::st {

HRPCOutputChannelImpl::HRPCOutputChannelImpl(
    const SessionImplPtr& session,
    CallID call_id,
    ChannelCode code,
    bool call_side
):
    session_(session),
    call_id_(call_id),
    code_(code),
    closed_(),
    call_side_(call_side)
{}


PoolSharedPtr<Session> HRPCOutputChannelImpl::session() {
    return session_;
}

uint64_t HRPCOutputChannelImpl::window() const {
    // Read when needed: a call's channels are made before the session is
    // negotiated, and the window is the smaller of the two sides' sizes.
    return session_->channel_buffer_size();
}

bool HRPCOutputChannelImpl::window_closed() const {
    return session_->channel_windows() && bytes_in_flight() >= window();
}

Expected<void> HRPCOutputChannelImpl::push(const Message& msg)
{
    if (closed_) [[unlikely]] {
        return make_error(ErrorCode::CLOSED, "HRPC: output channel {} of call {} is closed", code_, call_id_);
    }

    MessageType msg_type = call_side_ ? MessageType::CALL_CHANNEL_MESSAGE : MessageType::CONTEXT_CHANNEL_MESSAGE;
    MEMORIA_TRY_VOID_CONTEXT(session_->send_message(
        0,
        msg.doc(),
        [&](MessageHeader& header){
            header.set_message_type(msg_type);
            header.set_call_id(call_id_);
            header.set_channel_code(code_);
        },
        false,
        // After the negotiation, with the framed size: wait for the window,
        // then count the bytes before they are written. Counted first because
        // the write may suspend this fiber, and the receiver's credit for
        // these bytes may be handled before it resumes.
        [&](size_t size) -> Expected<void> {
            if (window_closed() && !closed_) {
                wait_for_lease();
            }
            if (closed_) [[unlikely]] {
                return make_error(ErrorCode::CLOSED, "HRPC: output channel {} of call {} is closed", code_, call_id_);
            }
            sent_bytes_ += size;
            return {};
        }
    ), "HRPC: pushing to output channel {} of call {}", code_, call_id_);

    return {};
}

Expected<void> HRPCOutputChannelImpl::close()
{
    if (peer_ended_) {
        return {};
    }

    do_close_channel();

    MessageType msg_type = call_side_ ? MessageType::CALL_CLOSE_INPUT_CHANNEL : MessageType::CONTEXT_CLOSE_INPUT_CHANNEL;

    MEMORIA_TRY_VOID_CONTEXT(session_->send_header_message(
        0,
        [&](MessageHeader& header){
            header.set_message_type(msg_type);
            header.set_call_id(call_id_);
            header.set_channel_code(code_);
        }
    ), "HRPC: closing output channel {} of call {}", code_, call_id_);
    return {};
}

void HRPCOutputChannelImpl::do_close_channel() {
    closed_ = true;
    peer_ended_ = true;
    notify_lease_ready();
}

void HRPCOutputChannelImpl::stop_channel() {
    closed_ = true;
    notify_lease_ready();
}

Expected<void> HRPCOutputChannelImpl::add_credit(uint64_t consumed)
{
    if (consumed < credited_bytes_) [[unlikely]] {
        return make_error(ErrorCode::PARSE_ERROR,
            "HRPC: the credit {} is below the previous one, {}", consumed, credited_bytes_);
    }
    if (consumed > sent_bytes_) [[unlikely]] {
        return make_error(ErrorCode::PARSE_ERROR,
            "HRPC: the credit {} is above the {} bytes sent", consumed, sent_bytes_);
    }

    credited_bytes_ = consumed;
    if (!window_closed()) {
        notify_lease_ready();
    }
    return {};
}

}
