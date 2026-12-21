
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

#include <memoria/hrpc/hrpc_impl_context.hpp>
#include <memoria/hrpc/hrpc_impl_session.hpp>

namespace memoria::hrpc::st {

HRPCContextImpl::HRPCContextImpl(
        SessionImplPtr session,
        CallID call_id,
        const EndpointID& endpoint_id,
        Request request
):
    session_(session),
    call_id_(call_id),
    endpoint_id_(endpoint_id),
    request_(request)
{

}

void HRPCContextImpl::post_create()
{
    // Output stream at the Call side becomes input stream
    // here at the Context die and vice versa.
    for (size_t c = 0; c < request_.output_channels(); c++) {
        input_channels_.push_back(make_input_channel(c));
    }

    for (size_t c = 0; c < request_.input_channels(); c++) {
        output_channels_.push_back(make_output_channel(c));
    }
}

PoolSharedPtr<Session> HRPCContextImpl::session() {
    return session_;
}

bool HRPCContextImpl::close_channel(bool input, ChannelCode code)
{
    if (input) {
        if (code < input_channels_.size()) {
            input_channels_[code]->do_close_channel();
            return true;
        }
    }
    else {
        if (code < output_channels_.size()) {
            output_channels_[code]->do_close_channel();
            return true;
        }
    }
    return false;
}

void HRPCContextImpl::cancel_call()
{
    for (auto i_s: input_channels_) {
        i_s->do_cancel_channel();
    }

    for (auto o_s: output_channels_) {
        o_s->stop_channel();
    }

    // Once: a CANCEL_CALL, the session's end and the read loop's end each
    // cancel (M-R6: the listener ran two or three times).
    const bool first = !cancelled_;
    cancelled_ = true;
    if (first && cancel_listener_) {
        run_async(cancel_listener_);
    }
}

void HRPCContextImpl::end_call()
{
    for (auto i_s: input_channels_) {
        i_s->do_fail_channel();
    }

    cancel_call();

    // The peer is gone: nothing to tell it.
    for (auto o_s: output_channels_) {
        o_s->do_close_channel();
    }
}

void HRPCContextImpl::finish_output_channels()
{
    for (auto o_s: output_channels_) {
        (void)o_s->close();
    }
}

InputChannelImplPtr HRPCContextImpl::input_channel_impl(ChannelCode code)
{
    if (code < input_channels_.size()) {
        return input_channels_[code];
    }
    return {};
}

OutputChannelImplPtr HRPCContextImpl::output_channel_impl(ChannelCode code)
{
    if (code < output_channels_.size()) {
        return output_channels_[code];
    }
    return {};
}

}
