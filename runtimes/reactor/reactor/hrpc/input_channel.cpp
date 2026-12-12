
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

#include <memoria/reactor/hrpc/input_channel.hpp>
#include <memoria/hrpc/hrpc_impl_session.hpp>

namespace memoria::reactor::hrpc {


PoolSharedPtr<st::Session> ReactorHRPCInputChannel::session() {
    return session_;
}

bool ReactorHRPCInputChannel::is_closed() {
    return channel_.is_closed();
}

Expected<bool> ReactorHRPCInputChannel::pop(Message& msg)
{
    uint64_t size{};
    bool success = channel_.pop(msg, size);
    if (!success && channel_.cancelled()) [[unlikely]] {
        return make_error(ErrorCode::CLOSED,
            "HRPC: input channel {} of call {} ended with the call's cancellation", channel_code_, call_id_);
    }
    if (!success && channel_.failed()) [[unlikely]] {
        return make_error(ErrorCode::CLOSED,
            "HRPC: input channel {} of call {} ended with its session", channel_code_, call_id_);
    }

    if (success) {
        // Counted as the sender counts: the framed size.
        consumed(size);
    }
    return success;
}

ReactorHRPCInputChannel::~ReactorHRPCInputChannel() noexcept
{
    // Messages never read: the transport gets their bytes back as credit.
    if (uint64_t unread = channel_.drop(); unread > 0) {
        session_->input_released(call_id_, channel_code_, side(), unread);
    }
    if (channel_.ended() || session_->is_closed()) {
        return;
    }

    MessageType type = call_side_ ? MessageType::CALL_CLOSE_OUTPUT_CHANNEL : MessageType::CONTEXT_CLOSE_OUTPUT_CHANNEL;
    // Sent from a fiber of its own: sending may suspend, a destructor must
    // not. A session that ends first makes the send fail, which is fine.
    session_->run_async([session = session_, type, call_id = call_id_, code = channel_code_]{
        (void)session->send_header_message(0, [&](MessageHeader& header) {
            header.set_message_type(type);
            header.set_call_id(call_id);
            header.set_channel_code(code);
        });
    });
}

Expected<void> ReactorHRPCInputChannel::close()
{
    if (uint64_t unread = channel_.clean_and_close(); unread > 0) {
        session_->input_released(call_id_, channel_code_, side(), unread);
    }
    if (call_side_) {
        // A completed call waits for no more data on this channel.
        session_->release_call_if_done(call_id_);
    }

    MessageType type;
    if (call_side_) {
        type = MessageType::CALL_CLOSE_OUTPUT_CHANNEL;
    }
    else {
        type = MessageType::CONTEXT_CLOSE_OUTPUT_CHANNEL;
    }

    MEMORIA_TRY_VOID_CONTEXT(session_->send_header_message(
        0,
        [&](MessageHeader& header) {
            header.set_message_type(type);
            header.set_call_id(call_id_);
            header.set_channel_code(channel_code_);
        }
    ), "HRPC: closing input channel {} of call {}", channel_code_, call_id_);
    return {};
}

void ReactorHRPCInputChannel::new_message(Message&& msg, uint64_t size)
{
    if (!channel_.ended()) {
        channel_.push(std::move(msg), size);
    }
    else {
        // Closed here: dropped, and its bytes are the transport's credit.
        session_->input_released(call_id_, channel_code_, side(), size);
    }
}

void ReactorHRPCInputChannel::do_close_channel() {
    channel_.close();
}

void ReactorHRPCInputChannel::do_fail_channel() {
    channel_.fail();
}

void ReactorHRPCInputChannel::do_cancel_channel() {
    channel_.fail(true);
}

}
