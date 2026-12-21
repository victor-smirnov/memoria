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

#include <vector>

namespace memoria::hrpc::st {

class HRPCCallImpl: public Call {
protected:
    SessionImplPtr session_;
    Request request_;
    Response response_;
    // Set when the call ended without a response.
    Error error_;
    bool completed_{};
    CallID call_id_;

    std::vector<InputChannelImplPtr> input_channels_;
    std::vector<OutputChannelImplPtr> output_channels_;

    CallCompletionFn completion_fn_;

public:
    HRPCCallImpl(
            const SessionImplPtr& session,
            CallID call_id,
            Request request,
            CallCompletionFn completion_fn
    );

    void post_create();

    // Returns when the call has completed.
    virtual void wait_for_response()     = 0;
    virtual void notify_response_ready() = 0;
    virtual void run_async(std::function<void()> fn) = 0;

    PoolSharedPtr<Session> session() override;

    CallID call_id() override {
        return call_id_;
    }

    Request request() override {
        return request_;
    }

    Expected<Response> response() override;

    Expected<Response> wait() override;

    bool is_completed() override {
        return completed_;
    }

    void on_complete(CallCompletionFn fn) override;

    Expected<void> cancel() override;

    // Completes the call with the peer's response. The output channels close:
    // the peer's context, which read them, has ended, and no credit comes
    // for them any more.
    void set_response(Response rs);

    // Completes the call with an error: the session ended, or the response
    // was malformed. The call's channels fail too. On a call that has
    // completed, only its input channels that are still open fail.
    void fail(Error&& error);

    // Every input channel has ended: closed by either side or failed.
    bool input_channels_ended() const;

    size_t input_channels() override {
        return input_channels_.size();
    }

    size_t output_channels() override {
        return output_channels_.size();
    }

    PoolSharedPtr<InputChannel> input_channel(size_t idx) override
    {
        if (idx < input_channels_.size()) {
            return input_channels_[idx];
        }
        else {
            panic("HRPC: input channel {} is out of range, the call has {}", idx, input_channels_.size());
        }
    }

    PoolSharedPtr<OutputChannel> output_channel(size_t idx) override
    {
        if (idx < output_channels_.size()) {
            return output_channels_[idx];
        }
        else {
            panic("HRPC: output channel {} is out of range, the call has {}", idx, output_channels_.size());
        }
    }

    // The channels of that code, or null: a peer's message for a code the
    // call does not have is malformed.
    InputChannelImplPtr input_channel_impl(ChannelCode code);
    bool close_channel(bool input, ChannelCode code);

    // The output channel of that code, or null.
    OutputChannelImplPtr output_channel_impl(ChannelCode code);

protected:
    virtual InputChannelImplPtr make_input_channel(ChannelCode code) = 0;
    virtual OutputChannelImplPtr make_output_channel(ChannelCode code) = 0;

    void complete();
    void run_completion();
};


}
