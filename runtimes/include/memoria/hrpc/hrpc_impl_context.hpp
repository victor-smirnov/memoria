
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

class HRPCContextImpl: public Context {
protected:
    SessionImplPtr session_;
    CallID call_id_;
    EndpointID endpoint_id_;
    Request request_;

    std::vector<InputChannelImplPtr> input_channels_;
    std::vector<OutputChannelImplPtr> output_channels_;

    bool cancelled_{};

    CancelCallListenerFn cancel_listener_;

public:
    HRPCContextImpl(SessionImplPtr session, CallID call_id, const EndpointID& endpoint_id, Request request);

    void post_create();

    PoolSharedPtr<Session> session() override;

    Request request() override {
        return request_;
    }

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

    MaybeObject get(NamedCode name) override {
        return {};
    }

    void set(NamedCode name, MaybeObject object) override {}

    EndpointID endpoint_id() override {
        return endpoint_id_;
    }

    // The channels of that code, or null: a peer's message for a code the
    // call does not have is malformed.
    InputChannelImplPtr input_channel_impl(ChannelCode code);

    bool close_channel(bool input, ChannelCode code);

    // The output channel of that code, or null.
    OutputChannelImplPtr output_channel_impl(ChannelCode code);

    // The caller cancelled the call: the input channels fail as cancelled,
    // the output channels stop. The output channels still tell the peer
    // when the handler finishes.
    void cancel_call();

    // The session ended: the input channels fail (ErrorCode::CLOSED), the
    // output channels close, the call is cancelled.
    void end_call();

    // The handler has finished: each output channel the peer has not seen
    // end is closed toward it, as close() does. The send's failure means
    // the session has ended, and there is no one to tell.
    void finish_output_channels();


    bool is_cancelled() override {
        return cancelled_;
    }

    void set_cancel_listener(CancelCallListenerFn fn) override
    {
        if (cancelled_) {
            fn();
        }
        else {
            cancel_listener_ = fn;
        }
    }

protected:

    virtual void run_async(std::function<void()> fn) = 0;
    virtual InputChannelImplPtr  make_input_channel(ChannelCode code)  = 0;
    virtual OutputChannelImplPtr make_output_channel(ChannelCode code) = 0;
};

}
