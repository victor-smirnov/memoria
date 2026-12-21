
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

#include <memoria/hrpc/hrpc_impl_input_channel.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>

namespace memoria::reactor::hrpc {

using namespace memoria::hrpc;

class ReactorHRPCInputChannel final:
        public st::HRPCInputChannelImpl,
        public pool::enable_shared_from_this<ReactorHRPCInputChannel>
{
    using Base = st::HRPCInputChannelImpl;

protected:

    // The received messages with their framed sizes. The sender's window
    // bounds it (HRPCInputChannelImpl::receive()).
    class UnboundedChannel {
        struct Entry {
            Message message;
            uint64_t size;
        };

        std::list<Entry> messages_;
        fibers::mutex mutex_;
        fibers::condition_variable waiter_;
        bool closed_{};
        bool failed_{};
        bool cancelled_{};
    public:

        void push(Message&& msg, uint64_t size) {
            messages_.push_front(Entry{std::move(msg), size});
            waiter_.notify_all();
        }

        // True with a message and its size; false when closed and drained. A
        // failed channel, drained, is `failed()`.
        bool pop(Message& target, uint64_t& size)
        {
            if (should_wait()) {
                wait_for_message();
            }

            if (messages_.size()) {
                target = std::move(messages_.back().message);
                size = messages_.back().size;
                messages_.pop_back();
                return true;
            }

            return false;
        }

        // Closed by either side or failed, drained or not.
        bool ended() const {return closed_;}

        bool failed() const {return failed_;}

        bool cancelled() const {return cancelled_;}

        // Closed because the session ended, or the call was cancelled,
        // before the peer closed it.
        void fail(bool cancelled = false) {
            if (!closed_) {
                failed_ = true;
                cancelled_ = cancelled;
                closed_ = true;
            }
            waiter_.notify_all();
        }

        bool is_closed() const {return closed_ && messages_.empty();}

        void close() {
            closed_ = true;
            waiter_.notify_all();
        }

        // Closes and drops the messages not read; returns their framed bytes.
        uint64_t clean_and_close() {
            closed_ = true;
            uint64_t bytes = drop();
            waiter_.notify_all();
            return bytes;
        }

        // Drops the messages not read; returns their framed bytes.
        uint64_t drop() {
            uint64_t bytes = 0;
            for (auto& e: messages_) {
                bytes += e.size;
            }
            messages_.clear();
            return bytes;
        }

    private:
        bool should_wait() const {
            return messages_.size() == 0 && !closed_;
        }

        void wait_for_message()
        {
            std::unique_lock<fibers::mutex> lock_(mutex_);
            waiter_.wait(lock_, [&]() -> bool {
                return messages_.size() > 0 || closed_;
            });
        }
    };

    UnboundedChannel channel_;

public:
    ReactorHRPCInputChannel(
        st::SessionImplPtr session,
        CallID call_id,
        ChannelCode stream_id,
        bool call_side
    ): Base(session, call_id, stream_id, call_side)
    {}

    // A channel dropped before it ended (a call released while its peer
    // still sends) tells the sender, whose push() would otherwise wait for
    // credit that never comes.
    ~ReactorHRPCInputChannel() noexcept;

    ChannelCode code() override {
        return channel_code_;
    }

    PoolSharedPtr<st::Session> session() override;

    bool is_closed() override;

    bool has_ended() override {
        return channel_.ended();
    }

    Expected<bool> pop(Message& msg) override;

    Expected<void> close() override;

    void new_message(Message&& msg, uint64_t size) override;
    void do_close_channel() override;
    void do_fail_channel() override;
    void do_cancel_channel() override;
private:
};


}
