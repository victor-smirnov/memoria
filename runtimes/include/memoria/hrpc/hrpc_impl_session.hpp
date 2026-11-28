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

#include <memoria/hrpc/hrpc_impl_session_base.hpp>

namespace memoria::hrpc::st {

// A session over a MessageProvider: the transport of one session.
class HRPCSessionImpl: public HRPCSessionBase, public TransportEvents
{
    using Base = HRPCSessionBase;

protected:
    MessageProviderPtr message_provider_;
    // transport_closed(): why the transport closed itself.
    std::optional<Error> transport_error_;

public:
    HRPCSessionImpl(
        EndpointRepositoryImplPtr endpoints,
        MessageProviderPtr message_provider,
        ProtocolConfig config,
        SessionSide session_side
    ):
        Base(endpoints, config, session_side,
             message_provider->needs_session_id(),
             !message_provider->has_channel_flow_control(),
             !message_provider->has_call_flow_control()),
        message_provider_(message_provider)
    {
        message_provider_->set_events(this);
    }

    ~HRPCSessionImpl() noexcept override {
        message_provider_->set_events(nullptr);
    }

    void transport_call_failed(CallID call_id, Error&& error) override {
        fail_call(call_id, std::move(error));
    }

    void transport_channel_failed(CallID call_id, ChannelCode code, ChannelSide side, Error&& error) override {
        fail_input_channel(call_id, code, side, std::move(error));
    }

    void transport_closed(Error&& error) override
    {
        if (!transport_error_) {
            transport_error_.emplace(std::move(error));
        }
        wake_waiters();
    }


    Expected<void> handle_messages() override
    {
        if (auto started = start_session(); !started) [[unlikely]] {
            end_session(&started.error(), "");
            return std::move(started);
        }

        while (!is_closed())
        {
            auto raw_msg = message_provider_->read_message();
            if (!raw_msg) [[unlikely]] {
                if (closed_) {
                    // Closed by this side while the read was waiting: the
                    // read's failure is the close.
                    break;
                }
                auto err = with_context(std::move(raw_msg.error()), "HRPC: reading a message from {}", peer());
                Error error = std::move(err);
                end_session(&error, "");
                return std::unexpected(std::move(error));
            }

            if (!*raw_msg) {
                // The transport ended between messages.
                break;
            }

            if (auto handled = Base::handle_message(std::move(*raw_msg)); !handled) [[unlikely]] {
                end_session(&handled.error(), "");
                return std::move(handled);
            }

            if (has_parked_call()) [[unlikely]] {
                // A call past the limit: nothing more is read until a
                // handler finishes (docs/hrpc-quic.md, "Calls in flight on
                // TCP").
                (void)resume_parked_call();
            }
        }

        if (transport_error_ && !closed_) [[unlikely]] {
            // The transport closed itself while this loop was not reading.
            Error error = std::move(*transport_error_);
            transport_error_.reset();
            end_session(&error, "");
            return std::unexpected(std::move(error));
        }
        end_session(nullptr, "the transport ended");
        return {};
    }

    // The transport (for its own diagnostics).
    const MessageProviderPtr& provider() const noexcept {
        return message_provider_;
    }

    bool is_transport_closed() override {
        return message_provider_->is_closed();
    }

    U8String peer() override {
        return message_provider_->peer();
    }

    Optional<PeerIdentity> peer_identity() override {
        return message_provider_->peer_identity();
    }

    void channel_consumed(CallID call_id, ChannelCode code, ChannelSide side, uint64_t bytes) override {
        message_provider_->consumed(call_id, code, side, bytes);
    }

protected:
    Expected<Optional<CallID>> transport_call_id() override {
        return message_provider_->new_call_id();
    }

    void transport_declare_channels(CallID call_id, ChannelSide side, ChannelCode peer_channels) override {
        message_provider_->declare_channels(call_id, side, peer_channels);
    }

    bool transport_refuse_call(CallID call_id) override {
        return message_provider_->refuse_call(call_id);
    }

    void transport_close_reason(ErrorCode reason) override {
        message_provider_->set_close_reason(reason);
    }

    Expected<void> write_message(const MessageHeader& header, MessageBuffer&& buffer) override {
        return message_provider_->write_message(header, std::move(buffer));
    }

    Expected<void> close_transport() override {
        return message_provider_->close();
    }
};

}
