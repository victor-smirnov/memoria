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

#include <memoria/hrpc/hrpc_impl_call.hpp>
#include <memoria/hrpc/hrpc_impl_session.hpp>

namespace memoria::hrpc::st {

PoolSharedPtr<Session> HRPCCallImpl::session() {
    return session_;
}

HRPCCallImpl::HRPCCallImpl(
        const SessionImplPtr& session,
        CallID call_id,
        Request request,
        CallCompletionFn completion_fn
):
    session_(session),
    request_(request),
    call_id_(call_id),
    completion_fn_(completion_fn)
{
}

void HRPCCallImpl::post_create()
{
    for (size_t c = 0; c < request_.input_channels(); c++) {
        input_channels_.push_back(make_input_channel(c));
    }

    for (size_t c = 0; c < request_.output_channels(); c++) {
        output_channels_.push_back(make_output_channel(c));
    }
}

Expected<Response> HRPCCallImpl::response()
{
    if (!completed_) {
        panic("HRPC: the response of call {} is read before the call completed", call_id_);
    }

    if (!error_.empty()) {
        return std::unexpected(error_copy(error_));
    }
    return response_;
}

Expected<Response> HRPCCallImpl::wait()
{
    if (!completed_) {
        wait_for_response();
    }
    return response();
}

void HRPCCallImpl::on_complete(CallCompletionFn fn) {
    completion_fn_ = fn;
    if (completed_ && completion_fn_) {
        run_completion();    // M-R6: set after the completion, it never ran
    }
}

Expected<void> HRPCCallImpl::cancel()
{
    MEMORIA_TRY_VOID_CONTEXT(session_->send_header_message(
        0,
        [&](MessageHeader& header){
            header.set_message_type(MessageType::CANCEL_CALL);
            header.set_call_id(call_id_);
        }
    ), "HRPC: cancelling call {}", call_id_);
    return {};
}

void HRPCCallImpl::set_response(Response rs)
{
    if (completed_) {
        return;
    }

    response_ = rs;

    for (auto& ch: output_channels_) {
        ch->do_close_channel();
    }

    complete();
}

void HRPCCallImpl::fail(Error&& error)
{
    if (completed_) {
        for (auto& ch: input_channels_) {
            ch->do_fail_channel();
        }
        return;
    }

    error_ = std::move(error);

    for (auto& ch: input_channels_) {
        ch->do_fail_channel();
    }
    for (auto& ch: output_channels_) {
        ch->do_close_channel();
    }

    complete();
}

bool HRPCCallImpl::input_channels_ended() const
{
    for (auto& ch: input_channels_) {
        if (!ch->has_ended()) {
            return false;
        }
    }
    return true;
}

void HRPCCallImpl::complete()
{
    completed_ = true;
    notify_response_ready();

    if (completion_fn_) {
        run_completion();
    }
}

void HRPCCallImpl::run_completion()
{
    // The function and the response go with the fiber, not `this`: the call
    // may be released, and its slot in the pool reused, before the fiber
    // runs (M-R6: it read a freed call).
    auto rs = std::make_shared<Expected<Response>>(response());
    run_async([fn = completion_fn_, rs]{
        fn(std::move(*rs));
    });
}

InputChannelImplPtr HRPCCallImpl::input_channel_impl(ChannelCode code)
{
    if (code < input_channels_.size()) {
        return input_channels_[code];
    }
    return {};
}

bool HRPCCallImpl::close_channel(bool input, ChannelCode code)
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

OutputChannelImplPtr HRPCCallImpl::output_channel_impl(ChannelCode code)
{
    if (code < output_channels_.size()) {
        return output_channels_[code];
    }
    return {};
}

}
