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

#include <memoria/hrpc/common.hpp>
#include <memoria/hrpc/schema.hpp>
#include <memoria/hrpc/exceptions.hpp>

#include <memoria/core/error.hpp>
#include <memoria/core/memory/shared_ptr.hpp>
#include <memoria/core/tools/optional.hpp>

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// HRPC's interfaces (docs/hrpc-transport.md has the transport's part).
//
// Failures are Expected values (docs/error-model.md):
//   - the transport's I/O: ErrorCode::IO, with the peer in the message;
//   - a malformed or unexpected message from the peer: ErrorCode::PARSE_ERROR
//     (the session ends; data from the peer is validated, never asserted);
//   - an operation on a closed session or channel, or a call the session
//     ended before its response: ErrorCode::CLOSED;
//   - misuse by local code (a channel index out of range, reading the
//     response of a call that has not completed): terminates.

namespace memoria::hrpc::st {

// The peer's certificate as this side's TLS verified it: a server's on a
// client, a client's on a server that requires client certificates (mTLS,
// docs/hrpc-quic.md, "Security"). For authorization by handlers.
struct PeerIdentity {
    // RFC 2253: "CN=node-3,O=Memoria cluster".
    std::string subject;
    std::string issuer;
    // The subject alternative names, each with its kind as OpenSSL prints
    // it: "DNS:node-3.cluster", "IP Address:10.0.0.5", "URI:spiffe://c/node-3",
    // "email:ops@example.com".
    std::vector<std::string> names;
    // SHA-256 of the DER certificate, lowercase hex, 64 digits.
    std::string fingerprint;

    // The first name of `kind` ("DNS"), without the kind; "" if none.
    std::string_view name_of(std::string_view kind) const noexcept
    {
        for (const std::string& n: names) {
            if (n.size() > kind.size() && n.compare(0, kind.size(), kind) == 0 && n[kind.size()] == ':') {
                return std::string_view(n).substr(kind.size() + 1);
            }
        }
        return {};
    }

    // For messages: the first DNS name, else the subject's CN, else the
    // fingerprint's first 16 digits.
    std::string display_name() const
    {
        if (auto dns = name_of("DNS"); !dns.empty()) {
            return std::string(dns);
        }
        for (std::size_t at = subject.find("CN="); at != std::string::npos; at = subject.find("CN=", at + 1)) {
            if (at == 0 || subject[at - 1] == ',') {
                std::size_t end = subject.find(',', at);
                return subject.substr(at + 3, end == std::string::npos ? std::string::npos : end - at - 3);
            }
        }
        return fingerprint.substr(0, 16);
    }
};

// A request handler. An error it returns goes to the caller as a response of
// StatusCode::ERROR with a MemoriaError (ErrorType::MEMORIA): the error's
// code and its one-line chain.
using RequestHandlerFn = std::function<Expected<Response> (PoolSharedPtr<Context>)>;

// kb-anchor: runtime.hrpc.endpoints
class EndpointRepository {
public:
    virtual void add_handler(const EndpointID& endpoint_id, RequestHandlerFn handler) = 0;
    virtual void remove_handler(const EndpointID& endpoint_id) = 0;
    virtual Optional<RequestHandlerFn> get_handler(const EndpointID& endpoint_id) = 0;

    static PoolSharedPtr<EndpointRepository> make();
};


class Server {
public:
    virtual ~Server() noexcept = default;

    [[nodiscard]] virtual Expected<void> listen() = 0;

    // Waits for the next peer and returns its session; the caller runs the
    // session's handle_messages(). ErrorCode::CLOSED once stop() began.
    [[nodiscard]] virtual Expected<PoolSharedPtr<Session>> new_session() = 0;

    // The graceful end (docs/hrpc-quic.md, "Graceful end"): refuses new
    // sessions, drains each open one (Session::drain(): SESSION_DRAIN, new
    // calls refused, running calls finish), and after `drain` closes the
    // sessions still open, whose calls then fail with ErrorCode::CLOSED.
    // Returns when every session it made has closed.
    [[nodiscard]] virtual Expected<void> stop(std::chrono::milliseconds drain) = 0;
};


class OutputChannel {
public:
    virtual ~OutputChannel() noexcept = default;

    virtual ChannelCode code() = 0;

    virtual PoolSharedPtr<Session> session() = 0;

    // ErrorCode::CLOSED when the channel is closed (by this side, by the
    // peer, or with its session).
    [[nodiscard]] virtual Expected<void> push(const Message& msg) = 0;

    // Closes the channel and tells the peer. Closing a closed channel does
    // nothing.
    [[nodiscard]] virtual Expected<void> close() = 0;
    virtual bool is_closed() = 0;
};


class InputChannel {
public:
    virtual ~InputChannel() noexcept = default;

    virtual ChannelCode code() = 0;

    virtual PoolSharedPtr<Session> session() = 0;

    virtual bool is_closed() = 0;

    // Stops reading and tells the peer.
    [[nodiscard]] virtual Expected<void> close() = 0;

    // The next message into `msg`: true; false when the peer has closed the
    // channel and every message is read; ErrorCode::CLOSED when the session
    // ended before the peer closed the channel.
    [[nodiscard]] virtual Expected<bool> pop(Message& msg) = 0;
};



// Called once when the call completes, with its response or the error that
// ended it.
using CallCompletionFn = std::function<void (Expected<Response>)>;


class Call {
public:
    virtual ~Call() noexcept = default;

    virtual PoolSharedPtr<Session> session() = 0;

    virtual CallID call_id()  = 0;

    virtual Request request()   = 0;

    // The response, once the call has completed (is_completed()). A
    // response of StatusCode::ERROR is a value: the call reached the peer.
    // ErrorCode::CLOSED when the session ended before the response came,
    // ErrorCode::PARSE_ERROR when the response was malformed. Reading it
    // before the call completed is a programming error.
    [[nodiscard]] virtual Expected<Response> response() = 0;

    // Waits until the call completes and returns response().
    [[nodiscard]] virtual Expected<Response> wait() = 0;

    virtual bool is_completed() = 0;

    virtual void on_complete(CallCompletionFn fn) = 0;

    // Asks the peer to cancel the call.
    [[nodiscard]] virtual Expected<void> cancel() = 0;

    virtual size_t input_channels() = 0;
    virtual size_t output_channels() = 0;

    virtual PoolSharedPtr<InputChannel> input_channel(size_t idx)  = 0;
    virtual PoolSharedPtr<OutputChannel> output_channel(size_t idx) = 0;
};

using CancelCallListenerFn = std::function<void()>;

class Context {
public:
    virtual ~Context() noexcept = default;

    virtual PoolSharedPtr<Session> session() = 0;

    virtual EndpointID endpoint_id() = 0;

    virtual Request request() = 0;

    virtual MaybeObject get(NamedCode name) = 0;
    virtual void set(NamedCode name, MaybeObject object) = 0;

    virtual size_t input_channels() = 0;
    virtual size_t output_channels() = 0;

    virtual PoolSharedPtr<InputChannel> input_channel(size_t idx)  = 0;
    virtual PoolSharedPtr<OutputChannel> output_channel(size_t idx) = 0;

    // True when the caller cancelled the call or the session ended.
    virtual bool is_cancelled() = 0;

    virtual void set_cancel_listener(CancelCallListenerFn fn) = 0;
};




class Session {
public:
    virtual ~Session() noexcept = default;

    virtual PoolSharedPtr<EndpointRepository> endpoints() = 0;

    // Sends the request. ErrorCode::CLOSED when the session is closed; the
    // transport's error when the request can't be sent.
    [[nodiscard]] virtual Expected<PoolSharedPtr<Call>> call(
            const EndpointID& endpoint_id,
            Request request,
            Optional<ShardID> shard_id,
            CallCompletionFn completion_fn
    ) = 0;

    [[nodiscard]] Expected<PoolSharedPtr<Call>> call(
            const EndpointID& endpoint_id,
            Request request
    ) {
        return call(endpoint_id, request, Optional<ShardID>{}, CallCompletionFn{});
    }

    [[nodiscard]] Expected<PoolSharedPtr<Call>> call(
            const EndpointID& endpoint_id,
            Request request,
            CallCompletionFn completion_fn
    ) {
        return call(endpoint_id, request, Optional<ShardID>{}, completion_fn);
    }

    [[nodiscard]] Expected<PoolSharedPtr<Call>> call(
            const EndpointID& endpoint_id,
            Request request,
            Optional<ShardID> shard_id
    ) {
        return call(endpoint_id, request, shard_id, CallCompletionFn{});
    }

    // Tells the peer and closes the transport. The calls still waiting fail
    // with ErrorCode::CLOSED. The error is the transport's, when the close
    // message can't be sent; the session is closed either way.
    [[nodiscard]] virtual Expected<void> close() = 0;
    virtual bool is_closed() = 0;

    // Closes the transport without telling the peer: for one that stopped
    // reading, whose close message would wait for it (a server's stop()
    // past its drain deadline). The calls still waiting fail with
    // ErrorCode::CLOSED, `why` in the message.
    virtual void terminate(std::string_view why) = 0;

    // Begins the graceful end of this side: tells the peer (SESSION_DRAIN,
    // when the peer announced it understands it) that its calls not yet
    // received will be refused, refuses them as they arrive (the caller's
    // call fails with ErrorCode::REFUSED and may be retried elsewhere), and
    // makes no new calls (call() returns REFUSED). When the running handlers
    // and this side's calls have ended, the session closes itself. A server
    // closes what is left after its deadline (Server::stop()).
    [[nodiscard]] virtual Expected<void> drain() = 0;
    // This side drains.
    virtual bool is_draining() = 0;
    // The peer sent SESSION_DRAIN: calls made from now on return REFUSED, and
    // calls the peer will not serve have failed with REFUSED; the others
    // finish. The listener runs once, in a fiber of its own, when the drain
    // arrives (at once if it has).
    virtual bool peer_draining() = 0;
    virtual void set_drain_listener(std::function<void()> fn) = 0;

    // Reads and handles the peer's messages until the session ends; then
    // fails the calls still waiting (ErrorCode::CLOSED) and cancels the
    // running handlers. Returns normally when the session was closed by
    // either side or the transport reached its end between messages, and
    // with the error when the transport failed or the peer sent a malformed
    // message.
    [[nodiscard]] virtual Expected<void> handle_messages() = 0;

    // The peer's verified certificate (PeerIdentity); none on a transport
    // without TLS, or when the peer presented none (a client on a port that
    // does not ask for client certificates).
    virtual Optional<PeerIdentity> peer_identity() {
        return {};
    }
};


// A message's bytes with what keeps them alive: the compactified document a
// message was framed in, or the buffer of a message of only a header. A
// transport that sends after write_message() returns (HTTP/2, HTTP/3) keeps
// it instead of copying the bytes. Move-only.
class MessageBuffer {
    Doc doc_;
    RawMessagePtr raw_{nullptr, ::free};
    uint8_t* data_{};

public:
    MessageBuffer(Doc doc, uint8_t* data) noexcept: doc_(std::move(doc)), data_(data) {}
    explicit MessageBuffer(RawMessagePtr raw) noexcept: raw_(std::move(raw)), data_(raw_.get()) {}

    MessageBuffer(MessageBuffer&&) noexcept = default;
    MessageBuffer& operator=(MessageBuffer&&) noexcept = default;

    const uint8_t* data() const noexcept {return data_;}
};

// What a transport with a stream per call and channel tells its session
// apart from messages (QUIC: a peer that resets a stream). The provider
// calls these from read_message(), in the order of the messages around them,
// on the session's thread.
class TransportEvents {
public:
    virtual ~TransportEvents() = default;

    // The peer ended call `call_id` of this side without a response: the
    // call fails with `error` (ErrorCode::CLOSED).
    virtual void transport_call_failed(CallID call_id, Error&& error) = 0;

    // The sender of an input channel of this side ended it without a close:
    // pop() returns `error` (ErrorCode::CLOSED) once the channel is drained.
    virtual void transport_channel_failed(CallID call_id, ChannelCode code, ChannelSide side, Error&& error) = 0;

    // The transport closed itself, for `error` (TCP: the write timeout).
    // The session's loop reports it when it is not reading at the time (it
    // waits for a handler slot); fibers that wait on the session wake. The
    // default does nothing.
    virtual void transport_closed(Error&& error) {}
};

// The transport of one session: an ordered, reliable stream of whole
// messages in both directions (docs/hrpc-transport.md).
class MessageProvider {
public:
    virtual ~MessageProvider() = default;

    // True when the transport carries more than one session, so each message
    // has the session ID in its header.
    virtual bool needs_session_id() = 0;

    // The next whole message: its header (MessageHeader) and its document,
    // in one buffer of header.message_size() bytes. An empty pointer when the
    // transport ended in an orderly way between messages. ErrorCode::IO for
    // the transport's failures, END_OF_FILE when it ended inside a message,
    // PARSE_ERROR for a frame that can't be a message (a size below
    // MessageHeader::basic_size() or above MESSAGE_SIZE_LIMIT).
    [[nodiscard]] virtual Expected<RawMessagePtr> read_message() = 0;

    // Sends header.message_size() bytes at `data`, the header first.
    // ErrorCode::CLOSED when the transport is closed.
    [[nodiscard]] virtual Expected<void> write_message(const MessageHeader& header, const uint8_t* data) = 0;

    // The same with the buffer handed over: a transport that keeps messages
    // until they are sent takes it instead of copying. The default writes at
    // once.
    [[nodiscard]] virtual Expected<void> write_message(const MessageHeader& header, MessageBuffer&& buffer) {
        return write_message(header, buffer.data());
    }

    [[nodiscard]] virtual Expected<void> close() = 0;
    virtual bool is_closed() = 0;

    // The peer, for error messages: the transport, the address and, for a
    // multiplexed transport, the stream ("tcp 127.0.0.1:3145").
    virtual U8String peer() = 0;

    // The hooks below are for a transport that maps calls and channels to
    // streams of its own (QUIC, docs/hrpc-quic.md, "The HRPC side"). Their
    // defaults are what TCP and HTTP need.

    // The ID of a call this side is about to make. None: the session takes
    // the next ID of its own counter (even on the client, odd on the server,
    // from 2). A transport that names calls by their streams returns the new
    // call stream's ID (QUIC: the stream ID, 0 for the client's first call)
    // and may wait here for the peer's credit to open one. The ID must be new
    // in the session; the session sends the CALL with it next. An error
    // fails the call (ErrorCode::CLOSED when the transport is closed).
    [[nodiscard]] virtual Expected<Optional<CallID>> new_call_id() {
        return Optional<CallID>{};
    }

    // pop() took a message of `bytes` framed bytes (its message_size()) out
    // of an input channel of this side: channel `code` of call `call_id`, a
    // call's channel or a context's (`side`). A transport with its own flow
    // control returns the bytes to the channel's sender as credit (QUIC:
    // extends the channel stream's limit). Called on the session's thread
    // from the fiber that popped; it should not wait. A channel message the
    // session drops (its call or context is gone, its channel was closed
    // here or released with messages unread) is reported too, so that every
    // byte the transport delivered comes back as credit. The default does
    // nothing.
    virtual void consumed(CallID call_id, ChannelCode code, ChannelSide side, uint64_t bytes) {}

    // The session to tell of the events above, or nullptr when it goes. Set
    // when the session is made. The default ignores it.
    virtual void set_events(TransportEvents* events) {}

    // The session knows call `call_id` (`side`: CALL for a call this side
    // makes, CONTEXT for the peer's): `peer_channels` is the number of its
    // channels that the peer sends on (our call's input channels, the peer's
    // call's output channels). A transport with a stream per channel treats
    // a stream for another channel of the call as the peer's protocol error.
    // Called before the call's CALL is sent, and when the peer's CALL is
    // handled. The default does nothing.
    virtual void declare_channels(CallID call_id, ChannelSide side, ChannelCode peer_channels) {}

    // The session does not run the peer's call `call_id` (this side drains).
    // True: the transport has told the peer itself (QUIC: the call stream is
    // reset with HRPC_REFUSED). False, the default: the session answers with
    // a response of HrpcErrors::REFUSED.
    virtual bool refuse_call(CallID call_id) {
        return false;
    }

    // The session ends because of `reason`, before it closes the transport:
    // UNSUPPORTED (the peer's protocol version), PARSE_ERROR (the peer's
    // message was malformed). A transport with close codes sends the one
    // that names it (QUIC: HRPC_VERSION_ERROR, HRPC_PROTOCOL_ERROR). The
    // default does nothing.
    virtual void set_close_reason(ErrorCode reason) {}

    // True when the transport does the channels' flow control (QUIC: each
    // channel is a stream under its own credit, fed by consumed()). The
    // session then keeps no window of its own: push() does not wait for
    // credit, no credit messages are sent, the receiver checks no window,
    // and a credit message from the peer is malformed. False (TCP, HTTP):
    // the session's window of protocol version 2. Read once, when the
    // session is made.
    virtual bool has_channel_flow_control() {
        return false;
    }

    // True when the transport limits the calls the peer has in flight
    // itself (QUIC: the call streams' credit). False: the session does
    // (ProtocolConfig::max_concurrent_calls(), sent in SESSION_START; the
    // peer's call() waits at the limit). The default is
    // has_channel_flow_control(): a transport with a stream per channel has
    // one per call too. Read once, when the session is made.
    virtual bool has_call_flow_control() {
        return has_channel_flow_control();
    }

    // The peer's verified certificate (Session::peer_identity()). The
    // default has none.
    virtual Optional<PeerIdentity> peer_identity() {
        return {};
    }
};


// A fresh error with the code and the one-line chain of `error`, for an
// error that more than one reader receives (Error is move-only).
inline Error error_copy(const Error& error) {
    return make_error(error_code(error), "{}", to_string(error));
}

}
