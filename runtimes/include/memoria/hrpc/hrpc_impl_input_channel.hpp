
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


#include <memoria/hrpc/hrpc_impl_common.hpp>

#include <list>

namespace memoria::hrpc::st {

class HRPCInputChannelImpl:
        public InputChannel,
        public pool::enable_shared_from_this<HRPCInputChannelImpl>
{
protected:
    SessionImplPtr session_;
    CallID call_id_;
    ChannelCode channel_code_;
    bool closed_;
    bool call_side_;

    // Framed bytes received, taken out of the channel, and the consumed
    // total last reported to the sender in a credit message.
    uint64_t received_bytes_{};
    uint64_t consumed_bytes_{};
    uint64_t reported_bytes_{};

public:
    HRPCInputChannelImpl(
        SessionImplPtr session,
        CallID call_id,
        ChannelCode stream_id,
        bool call_side
    );

    ChannelCode code() override {
        return channel_code_;
    }

    PoolSharedPtr<Session> session() override;

    // A message from the peer, with its framed size (message_size()). The
    // sender may start a message only while less than the window is in
    // flight, and what it counts as in flight is at least what this side
    // received and has not reported consumed. A message that starts at or
    // past the window is the peer's fault, ErrorCode::PARSE_ERROR. So the
    // channel holds at most the window less a byte plus one message. With
    // the transport's flow control the transport bounds it, and there is no
    // check here.
    Expected<void> receive(Message&& msg, uint64_t size);

    // Queues a message that passed the window check.
    virtual void new_message(Message&& msg, uint64_t size) = 0;

    uint64_t received_bytes() const {
        return received_bytes_;
    }

    uint64_t consumed_bytes() const {
        return consumed_bytes_;
    }

    ChannelSide side() const {
        return call_side_ ? ChannelSide::CALL : ChannelSide::CONTEXT;
    }

    // Closed by either side or failed, drained or not.
    virtual bool has_ended() = 0;

protected:
    // Counts a message taken out of the channel and tells the transport
    // (MessageProvider::consumed()). With the session's window, grants the
    // sender credit once half the window is consumed since the last grant.
    // The sender waits only with a full window in flight, so a grant is due
    // before it can block.
    void consumed(uint64_t size);

public:

    // The peer closed the channel: pop() returns false once it is drained.
    virtual void do_close_channel() = 0;

    // The session ended: pop() returns ErrorCode::CLOSED once it is drained.
    virtual void do_fail_channel() = 0;

    // The caller cancelled the call: pop() returns ErrorCode::CLOSED once it
    // is drained, saying so (M-R20, M-R6's open item: a cancelled handler
    // read a clean end of its inputs, as if the caller had sent them whole).
    virtual void do_cancel_channel() = 0;
private:
};

}
