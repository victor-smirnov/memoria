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

namespace memoria::hrpc::st {

// The sending side of a channel, with its flow control. Both sides count the
// same bytes: the framed size of each channel message (message_size(),
// header and document). The sender counts what it has sent, the receiver
// what it has taken out of the channel and reports that total in credit
// messages. push() waits while the bytes in flight (sent and not yet
// reported consumed) are at least the window, the session's negotiated
// channel buffer size; a message that starts below the window is sent whole,
// so at most one window less a byte plus one message is in flight. A
// transport with its own flow control turns the window off
// (HRPCSessionBase::channel_windows()); the bytes are still counted.
class HRPCOutputChannelImpl:
        public OutputChannel,
        public pool::enable_shared_from_this<HRPCOutputChannelImpl>
{
protected:
    SessionImplPtr session_;
    CallID call_id_;
    ChannelCode code_;
    bool closed_;
    // The peer knows the channel has ended: this side sent the close, the
    // peer closed it, or the peer's end is gone (the call completed, the
    // session ended).
    bool peer_ended_{};
    bool call_side_;

    // Framed bytes sent, and the receiver's last reported total consumed.
    uint64_t sent_bytes_{};
    uint64_t credited_bytes_{};

public:
    HRPCOutputChannelImpl(
        const SessionImplPtr& session,
        CallID call_id, ChannelCode code,
        bool call_side
    );

    // Returns when the window is open or the channel is closed.
    virtual void wait_for_lease()     = 0;
    virtual void notify_lease_ready() = 0;

    ChannelCode code() override {
        return code_;
    }

    PoolSharedPtr<Session> session() override;

    Expected<void> push(const Message& msg) override;

    // Closes the channel and tells the peer, unless the peer knows it has
    // ended. A cancelled channel is closed but not yet told.
    Expected<void> close() override;

    bool is_closed() override {
        return closed_;
    }

    // Closed locally, without a message to the peer, which knows: the peer
    // closed the channel, the call completed, the session ended.
    void do_close_channel();

    // Closed locally, and the peer is still to be told by close(): the
    // call was cancelled.
    void stop_channel();

    // The receiver's credit: the total of bytes it has consumed. It may not
    // go back, nor pass what was sent (ErrorCode::PARSE_ERROR).
    Expected<void> add_credit(uint64_t consumed);

    // The bytes the window allows in flight.
    uint64_t window() const;

    uint64_t bytes_in_flight() const {
        return sent_bytes_ - credited_bytes_;
    }

    uint64_t sent_bytes() const {
        return sent_bytes_;
    }

    uint64_t credited_bytes() const {
        return credited_bytes_;
    }

protected:
    bool window_closed() const;
};

}
