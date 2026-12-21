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

#include <memoria/core/tools/seeded_hash.hpp>
#include <memoria/hrpc/hrpc_impl_common.hpp>

#include <memoria/core/flat_map/flat_hash_map.hpp>

#include <memoria/hrpc/hrpc_impl_context.hpp>
#include <memoria/hrpc/hrpc_impl_call.hpp>
#include <memoria/hrpc/hrpc_impl_input_channel.hpp>
#include <memoria/hrpc/hrpc_impl_output_channel.hpp>

#include <logos/writ/image_check.hpp>

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace memoria::hrpc::st {

namespace detail {

// Runs a request handler and turns what it returns into the response to
// send: the handler's response, or an error response for the error it
// returned. TEMPORARY: a handler that still throws (tests, layers not yet
// converted) has its exception turned into an error response as before
// (hrpc_impl_handler.cpp, built with exceptions; docs/error-model.md).
Response run_request_handler(const RequestHandlerFn& handler, const PoolSharedPtr<Context>& ctx);

}

// The transport-neutral part of a session: the protocol state, the calls
// and contexts, and the validation of what the peer sends. The transport is
// reached through write_message(), is_transport_closed(), close_transport()
// and peer(), with the hooks transport_call_id() and channel_consumed()
// (HRPCSessionImpl puts a MessageProvider behind them); the runtime (fibers,
// threads) through wait_for_negotiation(), notify_negotiated() and
// run_async().
//
// A call this side made stays in calls_ until its response has arrived and
// each of its input channels has ended (closed by the peer, closed here, or
// failed with the session): on a transport with a stream per channel the
// response may come before the channels' last messages. The response
// completes the call for wait(); the input channels keep delivering.
class HRPCSessionBase: public Session {
protected:
    EndpointRepositoryImplPtr endpoints_;
    ProtocolConfig config_;

    ska::flat_hash_map<CallID, CallImplWeakPtr> calls_;
    // The peer chooses these IDs: hashed with a seed (M-R15: IDs picked to
    // collide doubled the table on every insert until memory ran out).
    ska::flat_hash_map<CallID, ContextImplPtr, SeededHash<CallID>> contexts_;

    // calls_ is swept of released calls when it reaches this size.
    size_t calls_sweep_at_{64};

    // No more messages are sent or handled: closed by this side, by the
    // peer, or ended by the transport.
    bool closed_{false};
    SessionSide session_side_;

    CallID call_id_cnt_;

    // The channel window, negotiated: the smaller of the two sides' sizes.
    uint64_t channel_buffer_size_;

    uint32_t default_header_opt_fields_{};

    using HeaderFn = std::function<void(MessageHeader&)>;


    bool negotiated_{};
    bool set_session_id_attr_;

    // The session's own channel window (protocol version 2): on, unless the
    // transport does the channels' flow control.
    bool channel_windows_;

    SessionID session_id_;

    // What the peer's SESSION_START announced (SessionFeatures).
    uint64_t peer_features_{};
    // The channels a peer's call may declare each way.
    uint64_t max_channels_per_call_;

    // The graceful end (drain()). This side refuses the peer's calls at
    // drain_limit_ and above (the largest of the peer's call IDs handled
    // before the drain, plus one); the peer refuses this side's calls at
    // peer_drain_limit_ and above.
    bool draining_{false};
    bool drain_close_scheduled_{false};
    CallID drain_limit_{};
    bool has_peer_call_{false};
    CallID max_peer_call_{};
    bool peer_draining_{false};
    CallID peer_drain_limit_{};
    std::function<void()> drain_listener_;

    // Calls in flight on a transport without call credit of its own
    // (docs/hrpc-quic.md, "Calls in flight on TCP"). This side runs at most
    // max_calls_ of the peer's calls at once and tells the peer so in its
    // SESSION_START; the peer's call() waits while it has that many without
    // a response. A CALL past the limit from a peer that does not wait is
    // parked, and the read loop stops until a handler finishes.
    bool call_window_;

    uint64_t max_calls_;
    uint64_t running_calls_{0};
    // The peer's limit (0: none) and this side's calls sent whose response
    // has not arrived.
    uint64_t peer_max_calls_{0};
    uint64_t calls_out_{0};

    // The session's input budget (ProtocolConfig::max_session_input_bytes())
    // and the delivered bytes not yet read.
    uint64_t input_budget_;
    uint64_t input_buffered_{};

    struct ParkedCall {
        RequestHandlerFn handler;
        ContextImplPtr ctx;
        CallID call_id;
    };
    std::optional<ParkedCall> parked_;

    // Fibers in wait_until().
    uint32_t event_waiters_{0};

public:
    HRPCSessionBase(
        EndpointRepositoryImplPtr endpoints,
        ProtocolConfig config,
        SessionSide session_side,
        bool set_session_id_attr,
        bool channel_windows,
        bool call_window
    ):
        endpoints_(endpoints),
        config_(config),
        session_side_(session_side),
        channel_buffer_size_(config.channel_buffer_size()),
        set_session_id_attr_(set_session_id_attr),
        channel_windows_(channel_windows),
        max_channels_per_call_(config.max_channels_per_call()),
        call_window_(call_window),
        max_calls_(call_window ? config.max_concurrent_calls() : 0),
        input_budget_(config.max_session_input_bytes())
    {
        session_id_ = SessionID::make_random();

        if (session_side_ == SessionSide::CLIENT) {
            call_id_cnt_ = 0;
        }
        else {
            call_id_cnt_ = 1;
        }

        if (set_session_id_attr_) {
            default_header_opt_fields_ = default_header_opt_fields_ | HeaderOptF::SESSION_ID;
        }
    }

    // Returns when the session is negotiated or closed.
    virtual void wait_for_negotiation() = 0;
    virtual void notify_negotiated() = 0;
    // Returns when `ready()` or the session is closed; notify_event() makes
    // the waiters look again. Use wait_until() and wake_waiters().
    virtual void wait_for_event(const std::function<bool()>& ready) = 0;
    virtual void notify_event() = 0;
    virtual void run_async(std::function<void()> fn) = 0;
    // Hands the message's buffer to the transport (MessageBuffer).
    virtual Expected<void> write_message(const MessageHeader& header, MessageBuffer&& buffer) = 0;
    virtual bool is_transport_closed() = 0;
    virtual Expected<void> close_transport() = 0;
    virtual U8String peer() = 0;
    // MessageProvider::consumed().
    virtual void channel_consumed(CallID call_id, ChannelCode code, ChannelSide side, uint64_t bytes) = 0;

    // A delivered message's bytes, read or dropped by its channel: out of
    // the session's input budget, and the transport's credit.
    void input_released(CallID call_id, ChannelCode code, ChannelSide side, uint64_t bytes)
    {
        input_buffered_ -= std::min(bytes, input_buffered_);
        if (input_budget_ && input_buffered_ <= input_budget_) {
            wake_waiters();
        }
        channel_consumed(call_id, code, side, bytes);
    }

    // The bytes of delivered channel messages not yet read.
    uint64_t input_buffered() const {
        return input_buffered_;
    }

    // The transport's ID for a new call; none: the session's counter.
    virtual Expected<Optional<CallID>> transport_call_id() = 0;
    // MessageProvider::declare_channels(), refuse_call(), set_close_reason().
    virtual void transport_declare_channels(CallID call_id, ChannelSide side, ChannelCode peer_channels) = 0;
    virtual bool transport_refuse_call(CallID call_id) = 0;
    virtual void transport_close_reason(ErrorCode reason) = 0;

    virtual CallImplPtr create_call(
            CallID call_id,
            Request request,
            CallCompletionFn completion_fn
    ) = 0;


    virtual Expected<void> start_session() {
        if (session_side_ == SessionSide::CLIENT) {
            return send_session_metadata();
        }
        return {};
    }

    virtual bool is_closed() override {
        return closed_ || is_transport_closed();
    }


    uint64_t channel_buffer_size() const {
        return channel_buffer_size_;
    }

    // False when the transport does the channels' flow control
    // (MessageProvider::has_channel_flow_control()).
    bool channel_windows() const {
        return channel_windows_;
    }

    // The calls in calls_, released ones not yet swept included.
    size_t registered_calls() const {
        return calls_.size();
    }

    // The peer's handlers this side runs now, and the limit on them (0: none,
    // or the transport has call credit of its own).
    uint64_t running_calls() const {
        return running_calls_;
    }

    uint64_t max_concurrent_calls() const {
        return max_calls_;
    }

    // The limit the peer asked for in its SESSION_START (0: none), and this
    // side's calls without a response under it.
    uint64_t peer_max_concurrent_calls() const {
        return peer_max_calls_;
    }

    uint64_t calls_in_flight() const {
        return calls_out_;
    }

    PoolSharedPtr<EndpointRepository> endpoints() override {
        return endpoints_;
    }


    Expected<PoolSharedPtr<Call>> call(
            const EndpointID& endpoint_id,
            Request request,
            Optional<ShardID> shard_id,
            CallCompletionFn completion_fn
    ) override {
        // Before the closed check: a session whose peer drained closes itself
        // when its calls end, and a call after it is still REFUSED (it may be
        // retried elsewhere).
        if (draining_ || peer_draining_) [[unlikely]] {
            return drain_refusal();
        }
        if (MMA_UNLIKELY(is_closed())) {
            return closed_error();
        }

        if (call_window_) {
            // The peer's limit comes with its SESSION_START.
            if (MMA_UNLIKELY(!negotiated_)) {
                wait_for_negotiation();
            }
            if (MMA_UNLIKELY(peer_max_calls_ && calls_out_ >= peer_max_calls_)) {
                wait_until([this] {
                    return calls_out_ < peer_max_calls_ || draining_ || peer_draining_;
                });
            }
            if (draining_ || peer_draining_) [[unlikely]] {
                return drain_refusal();
            }
            if (MMA_UNLIKELY(is_closed())) {
                return closed_error();
            }
            // Counted before anything can suspend this fiber.
            calls_out_++;
        }

        auto opened = open_call(endpoint_id, std::move(request), shard_id, std::move(completion_fn));
        if (!opened && call_window_) [[unlikely]] {
            calls_out_--;
            wake_waiters();
        }
        return opened;
    }

    Expected<PoolSharedPtr<Call>> open_call(
            const EndpointID& endpoint_id,
            Request request,
            Optional<ShardID> shard_id,
            CallCompletionFn completion_fn
    ) {
        MEMORIA_TRY_CONTEXT(auto assigned, transport_call_id(), "HRPC: opening a call to {}", peer());
        CallID call_id = assigned ? *assigned : next_call_id();
        if (calls_.find(call_id) != calls_.end()) {
            panic("HRPC: the transport to {} gave call ID {}, which is in use", peer(), call_id);
        }

        sweep_calls();

        // Registered before the request is sent: sending can suspend the
        // fiber, and the response may be handled before it resumes.
        auto call = create_call(call_id, request, completion_fn);
        calls_[call_id] = CallImplWeakPtr(call);
        transport_declare_channels(call_id, ChannelSide::CALL, request.input_channels());

        HeaderOptF shard = shard_id ? HeaderOptF::SHARD_ID : HeaderOptF::NONE;

        auto sent = send_message(HeaderOptF::ENDPOINT_ID | shard | 0, request.doc(), [&](MessageHeader& header){
            header.set_message_type(MessageType::CALL);
            header.set_call_id(call_id);

            if (shard_id) {
                header.set_opt_shard_id(shard_id.value());
            }

            header.set_opt_endpoint_id(endpoint_id);
        });

        if (!sent) [[unlikely]] {
            calls_.erase(call_id);
            return with_context(std::move(sent.error()), "HRPC: sending call {} to {}", call_id, peer());
        }

        return PoolSharedPtr<Call>(call);
    }

    // Checks a received header. The transport has checked that the message
    // has at least the basic header and that its buffer has message_size()
    // bytes.
    Expected<void> validate_header(const MessageHeader& header)
    {
        size_t size = header.message_size();
        if (size < MessageHeader::basic_size()) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: a message from {} has size {}, less than a header", peer(), size);
        }
        if (header.optionals() & ~(HeaderOptF::SESSION_ID | HeaderOptF::ENDPOINT_ID | HeaderOptF::SHARD_ID | HeaderOptF::CREDIT)) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: a message from {} has unknown header fields {:#x}", peer(), header.optionals());
        }
        if (header.header_size() > size) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: a message from {} has a header of {} bytes in {} bytes", peer(), header.header_size(), size);
        }
        if (header.message_type_code() >= MESSAGE_TYPES) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: a message from {} has unknown type {}", peer(), header.message_type_code());
        }
        if (header.message_type() == MessageType::CALL && !header.has_endpoint_id()) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: call {} from {} has no endpoint ID", header.call_id(), peer());
        }
        bool credit_type = header.message_type() == MessageType::CALL_CHANNEL_CREDIT ||
                           header.message_type() == MessageType::CONTEXT_CHANNEL_CREDIT;
        if (credit_type && !header.has_credit()) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: a credit message from {} has no credit field", peer());
        }
        if (!credit_type && header.has_credit()) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: a message of type {} from {} has a credit field", header.message_type_code(), peer());
        }
        if (set_session_id_attr_ && !header.has_session_id()) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: a message from {} has no session ID", peer());
        }
        return {};
    }

    // The message's document, read in place: it starts after the header and now
    // owns the buffer. A message of only a header has none (a null document).
    // The document's image is checked before it is read.
    Expected<Doc> extract_ctr(MessageHeader* header, RawMessagePtr&& buffer)
    {
        size_t header_size  = header->header_size();
        size_t message_size = header->message_size();

        if (message_size >= header_size + Doc::minimum_ctr_size())
        {
            std::span<const uint8_t> image(buffer.get() + header_size, message_size - header_size);
            if (auto fault = logos::writ::check_image(image)) {
                return make_error(ErrorCode::PARSE_ERROR,
                    "HRPC: the document of a message from {} is malformed at {}: {}", peer(), fault->path, fault->what);
            }

            auto deleter = buffer.get_deleter();
            std::unique_ptr<uint8_t[], void (*)(void*)> owned(buffer.release(), deleter);
            auto doc = Doc::from_buffer(std::move(owned), message_size, header_size);
            if (!doc) {
                return make_error(ErrorCode::PARSE_ERROR,
                    "HRPC: can't read the document of a message from {}", peer()).caused_by(std::move(doc.error()));
            }
            return std::move(*doc);
        }
        else if (message_size == header_size) {
            return Doc{};
        }
        else {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: a message from {} has {} bytes after its header, too few for a document",
                peer(), message_size - header_size);
        }
    }

    // Handles one message from the peer. An error is the peer's fault (a
    // malformed or unexpected message, ErrorCode::PARSE_ERROR) or this side's
    // failure to answer; either ends the session.
    virtual Expected<void> handle_message(RawMessagePtr&& raw_msg)
    {
        MessageHeader* header = ptr_cast<MessageHeader>(raw_msg.get());
        LOGOS_TRY_VOID(validate_header(*header));
        LOGOS_TRY(auto msg, extract_ctr(header, std::move(raw_msg)));

        MessageType type = header->message_type();

        if (!negotiated_ && type != MessageType::SESSION_START && type != MessageType::SESSION_CLOSE) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: message type {} from {} before the session start", (int)type, peer());
        }

        switch (type) {
        case MessageType::SESSION_START: {
            auto negotiated = negotiate(*header, std::move(msg));
            if (!negotiated) [[unlikely]] {
                if (session_side_ == SessionSide::SERVER && error_code(negotiated.error()) == ErrorCode::UNSUPPORTED) {
                    // The peer learns this side's version from its start
                    // and refuses it the same way. The session ends either
                    // way; a failure to send changes nothing.
                    (void)send_session_metadata();
                }
                return negotiated;
            }
            if (session_side_ == SessionSide::SERVER) {
                LOGOS_TRY_VOID(send_session_metadata());
            }
            return {};
        }
        case MessageType::SESSION_CLOSE: {
            end_session(nullptr, "the peer closed the session");
            return {};
        }
        case MessageType::CALL: {
            return invoke_handler(*header, std::move(msg));
        }
        case MessageType::CALL_CHANNEL_MESSAGE: {
            return handle_call_side_stream_message(*header, std::move(msg));
        }
        case MessageType::CONTEXT_CHANNEL_MESSAGE: {
            return handle_context_side_stream_message(*header, std::move(msg));
        }
        case MessageType::CALL_CLOSE_INPUT_CHANNEL: {
            return handle_call_close_stream(*header, true);
        }
        case MessageType::CONTEXT_CLOSE_INPUT_CHANNEL: {
            return handle_context_close_stream(*header, true);
        }
        case MessageType::CALL_CLOSE_OUTPUT_CHANNEL: {
            return handle_call_close_stream(*header, false);
        }
        case MessageType::CONTEXT_CLOSE_OUTPUT_CHANNEL: {
            return handle_context_close_stream(*header, false);
        }
        case MessageType::CANCEL_CALL: {
            handle_cancel_call(*header);
            return {};
        }
        case MessageType::RETURN: {
            return handle_return(*header, std::move(msg));
        }
        case MessageType::CALL_CHANNEL_CREDIT: {
            return handle_call_channel_credit(*header);
        }
        case MessageType::CONTEXT_CHANNEL_CREDIT: {
            return handle_context_channel_credit(*header);
        }
        case MessageType::SESSION_DRAIN: {
            return handle_session_drain(*header);
        }
        }

        panic("HRPC: message type {} passed validation", (int)type);
    }

    Expected<void> close() override
    {
        if (closed_) {
            return {};
        }

        Expected<void> result{};
        if (!is_transport_closed())
        {
            auto sent = send_header_message(0, [&](MessageHeader& header){
                header.set_message_type(MessageType::SESSION_CLOSE);
            }, true);
            if (!sent) {
                result = with_context(std::move(sent.error()), "HRPC: closing the session with {}", peer());
            }
        }

        end_session(nullptr, "the session was closed by this side");
        return result;
    }

    void terminate(std::string_view why) override
    {
        if (!closed_) {
            end_session(nullptr, why);
        }
    }

    Expected<void> drain() override
    {
        if (closed_ || draining_) {
            return {};
        }
        draining_ = true;
        drain_limit_ = has_peer_call_ ? max_peer_call_ + 1 : 0;
        // Calls waiting for the peer's limit are refused now.
        wake_waiters();
        if (!negotiated_) {
            // Nothing was asked yet.
            schedule_drain_close();
            return {};
        }
        Expected<void> result{};
        if (peer_features_ & static_cast<uint64_t>(SessionFeatures::SESSION_DRAIN))
        {
            auto sent = send_header_message(0, [&](MessageHeader& header){
                header.set_message_type(MessageType::SESSION_DRAIN);
                header.set_call_id(drain_limit_);
            }, true);
            if (!sent) {
                result = with_context(std::move(sent.error()), "HRPC: draining the session with {}", peer());
            }
        }
        maybe_finish_drain();
        return result;
    }

    bool is_draining() override {
        return draining_;
    }

    bool peer_draining() override {
        return peer_draining_;
    }

    void set_drain_listener(std::function<void()> fn) override
    {
        if (peer_draining_) {
            if (fn) {
                run_async(std::move(fn));
            }
            return;
        }
        drain_listener_ = std::move(fn);
    }


    Expected<size_t> send_message(const Doc& ctr, HeaderFn header_fn) {
        return send_message(0, ctr, header_fn);
    }

    // Called with the framed size of a message before it is written; an
    // error stops the send. A channel waits there for its window.
    using ReserveFn = std::function<Expected<void>(size_t)>;

    // Sends a document: compactified into one buffer with room for the header
    // in front of the image, the header written there, the whole sent as is.
    // Waits for the negotiation unless `force`, then calls `reserve` with the
    // framed size, if given. ErrorCode::CLOSED when the session is closed.
    // Returns the framed size.
    Expected<size_t> send_message(
            uint32_t optionals, const Doc& ctr, HeaderFn header_fn,
            bool force = false, const ReserveFn& reserve = {}
    )
    {
        if (MMA_UNLIKELY((!negotiated_) && !force))
        {
            wait_for_negotiation();
        }

        if (MMA_UNLIKELY(is_closed())) {
            return closed_error();
        }

        optionals |= default_header_opt_fields_;

        size_t header_size = MessageHeader::header_size_for(optionals);
        // A document this side built: a Writ failure is a programming error
        // or out of memory.
        auto ctr_imm = memoria::hrpc::detail::writ_must(
            logos::writ::compactify(ctr, logos::writ::CompactifyOpts{.front = header_size}),
            "frame message"
        );

        auto framed = ctr_imm.framed_span();
        if (!framed) {
            panic("HRPC: a compactified message has no frame");
        }
        auto data = *framed;

        MessageHeader* header = new (data.data()) MessageHeader(optionals);
        header->set_message_size(data.size());

        if (set_session_id_attr_) {
            header->set_opt_session_id(session_id_);
        }

        header_fn(*header);

        if (reserve) {
            LOGOS_TRY_VOID(reserve(data.size()));
            if (MMA_UNLIKELY(is_closed())) {
                return closed_error();
            }
        }

        LOGOS_TRY_VOID(write_message(*header, MessageBuffer(std::move(ctr_imm), data.data())));
        return data.size();
    }

    // Sends a message of only a header. `force` as above.
    Expected<void> send_header_message(uint32_t optionals, HeaderFn header_fn, bool force = false)
    {
        if (MMA_UNLIKELY((!negotiated_) && !force))
        {
            wait_for_negotiation();
        }

        if (MMA_UNLIKELY(is_closed())) {
            return closed_error();
        }

        optionals |= default_header_opt_fields_;

        size_t header_size = MessageHeader::header_size_for(optionals);
        auto buffer = allocate_system_zeroed<uint8_t>(header_size);
        MessageHeader* header = new (buffer.get()) MessageHeader(optionals);
        header->set_message_size(header_size);

        if (set_session_id_attr_) {
            header->set_opt_session_id(session_id_);
        }

        header_fn(*header);
        return write_message(*header, MessageBuffer(std::move(buffer)));
    }



    CallID next_call_id()
    {
        call_id_cnt_ += 2;
        return call_id_cnt_;
    }

    // Removes call `call_id` from calls_ once it is released, or completed
    // with every input channel ended.
    void release_call_if_done(CallID call_id)
    {
        auto ii = calls_.find(call_id);
        if (ii == calls_.end()) {
            return;
        }
        auto ptr = ii->second.lock();
        if (ptr.is_null() || (ptr->is_completed() && ptr->input_channels_ended())) {
            calls_.erase(ii);
            maybe_finish_drain();
        }
    }

    // While this side drains, or the peer does, and nothing runs any more (no
    // handler, no call of this side waiting or delivering), the session
    // closes, from a fiber of its own. The peer's drain too: no call can be
    // made on the session any more, and the peer's own close may be lost (over
    // QUIC it is a CONNECTION_CLOSE, one datagram, answered again only within
    // a closing period of three PTOs; review M-R7), as an HTTP/2 client
    // closes after GOAWAY once its streams end.
    void maybe_finish_drain()
    {
        if (!(draining_ || peer_draining_) || closed_ || drain_close_scheduled_ || !contexts_.empty()) {
            return;
        }
        for (auto& [id, weak]: calls_) {
            auto ptr = weak.lock();
            if (!ptr.is_null() && !(ptr->is_completed() && ptr->input_channels_ended())) {
                return;
            }
        }
        schedule_drain_close();
    }

    void schedule_drain_close()
    {
        if (drain_close_scheduled_) {
            return;
        }
        drain_close_scheduled_ = true;
        run_async([session = self()]() {
            (void)session->close();
        });
    }


    // The transport says the peer ended call `call_id` of this side without
    // a response (TransportEvents): the call fails with `error`.
    void fail_call(CallID call_id, Error&& error)
    {
        auto ii = calls_.find(call_id);
        if (ii == calls_.end()) {
            return;
        }
        auto ptr = ii->second.lock();
        if (!ptr.is_null()) {
            ptr->fail(std::move(error));
        }
        release_call_if_done(call_id);
    }

    // The transport says the sender of an input channel ended it without a
    // close: pop() returns ErrorCode::CLOSED once the channel is drained.
    void fail_input_channel(CallID call_id, ChannelCode code, ChannelSide side, Error&& error)
    {
        (void)error;
        if (side == ChannelSide::CALL)
        {
            auto ii = calls_.find(call_id);
            if (ii == calls_.end()) {
                return;
            }
            auto ptr = ii->second.lock();
            if (!ptr.is_null()) {
                if (auto ch = ptr->input_channel_impl(code); !ch.is_null()) {
                    ch->do_fail_channel();
                }
            }
            release_call_if_done(call_id);
        }
        else if (auto ctx = context(call_id); !ctx.is_null()) {
            if (auto ch = ctx->input_channel_impl(code); !ch.is_null()) {
                ch->do_fail_channel();
            }
        }
    }

    // Grants the sender of an input channel credit: `consumed` is the total
    // of framed bytes taken out of the channel so far. `call_side` is the
    // input channel's side: a call's input channel is its peer context's
    // output channel.
    Expected<void> send_channel_credit(CallID call_id, ChannelCode code, bool call_side, uint64_t consumed)
    {
        MessageType type;
        if (call_side) {
            type = MessageType::CALL_CHANNEL_CREDIT;
        }
        else {
            type = MessageType::CONTEXT_CHANNEL_CREDIT;
        }

        return send_header_message(HeaderOptF::CREDIT | 0, [&](MessageHeader& header){
            header.set_message_type(type);
            header.set_call_id(call_id);
            header.set_channel_code(code);
            header.set_opt_credit(consumed);
        });
    }


    // A handler of the peer's call is parked: the read loop waits in
    // resume_parked_call() before it reads on.
    bool has_parked_call() const {
        return parked_.has_value();
    }

    // Waits until a handler slot is free, then runs the parked call. False
    // when the session or its transport ended meanwhile: the call is dropped.
    bool resume_parked_call()
    {
        wait_until([this] {
            return running_calls_ < max_calls_;
        });
        ParkedCall parked = std::move(*parked_);
        parked_.reset();
        if (is_closed()) {
            contexts_.erase(parked.call_id);
            maybe_finish_drain();
            return false;
        }
        run_handler(parked.handler, parked.ctx, parked.call_id);
        return true;
    }

protected:
    virtual SessionImplPtr self() = 0;

    Unexpected closed_error() {
        return make_error(ErrorCode::CLOSED, "HRPC: the session with {} is closed", peer());
    }

    Unexpected drain_refusal() {
        return make_error(ErrorCode::REFUSED, "HRPC: the session with {} drains ({}); it makes no new calls",
                          peer(), draining_ ? "this side" : "the peer");
    }

    // wait_for_event() with the count of waiters, so that wake_waiters()
    // costs nothing while nobody waits.
    void wait_until(const std::function<bool()>& ready)
    {
        event_waiters_++;
        wait_for_event(ready);
        event_waiters_--;
    }

    void wake_waiters()
    {
        if (event_waiters_) {
            notify_event();
        }
    }

    // A handler's slot under max_calls_, given back before its response is
    // sent: the peer may send its next call as soon as it has the response.
    struct HandlerSlot {
        HRPCSessionBase* session;

        explicit HandlerSlot(HRPCSessionBase* s): session(s) {}
        HandlerSlot(const HandlerSlot&) = delete;
        HandlerSlot& operator=(const HandlerSlot&) = delete;

        void release()
        {
            if (session) {
                session->running_calls_--;
                if (session->parked_) {
                    session->wake_waiters();
                }
                session = nullptr;
            }
        }

        ~HandlerSlot() {
            release();
        }
    };
    friend struct HandlerSlot;

    // Ends the session once: closes the transport, wakes the fibers waiting
    // for the negotiation, fails the calls still waiting for a response
    // (ErrorCode::CLOSED, with `reason` or `why` in the message) and cancels
    // the running handlers.
    void end_session(const Error* reason, std::string_view why)
    {
        bool was_closed = closed_;
        closed_ = true;

        if (reason && !was_closed) {
            // The transport may name the reason in its close.
            transport_close_reason(error_code(*reason));
        }

        if (!is_transport_closed()) {
            // The session ends either way; a failure to close the transport
            // leaves nothing to do.
            (void)close_transport();
        }

        if (!was_closed) {
            notify_negotiated();
        }
        // call() waiting for the peer's limit, the read loop waiting for a
        // handler slot.
        wake_waiters();

        std::string text = reason ? to_string(*reason) : std::string(why);

        auto calls = std::move(calls_);
        calls_.clear();
        for (auto& call: calls) {
            auto ptr = call.second.lock();
            if (ptr) {
                ptr->fail(make_error(ErrorCode::CLOSED,
                    "HRPC: the session with {} ended before call {} completed: {}", peer(), call.first, text));
            }
        }

        // The handlers keep running; their channels close and they see
        // is_cancelled(). Each erases its context when it finishes.
        std::vector<ContextImplPtr> contexts;
        contexts.reserve(contexts_.size());
        for (auto& ctx: contexts_) {
            contexts.push_back(ctx.second);
        }
        for (auto& ctx: contexts) {
            ctx->end_call();
        }
    }

    static TinyMap root_record(const Doc& msg) {
        return msg.root_object().as_tiny_map();
    }

    // A message that must have a document whose root is a record.
    Expected<TinyMap> expect_record(const MessageHeader& header, const Doc& msg)
    {
        if (msg.root_object().is_null() || !msg.root_object().is_tiny_map()) {
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: message type {} of call {} from {} has no record",
                (int)header.message_type(), header.call_id(), peer());
        }
        return root_record(msg);
    }

    Unexpected no_channel_error(const MessageHeader& header) {
        return make_error(ErrorCode::PARSE_ERROR,
            "HRPC: message type {} from {} names channel {} that call {} does not have",
            (int)header.message_type(), peer(), header.channel_code(), header.call_id());
    }

    Expected<void> deliver_channel_message(const MessageHeader& header, const InputChannelImplPtr& channel, Message&& msg)
    {
        if (channel.is_null()) {
            return no_channel_error(header);
        }
        // Counted before: a channel that has ended releases it at once.
        input_buffered_ += header.message_size();
        MEMORIA_TRY_VOID_CONTEXT(channel->receive(std::move(msg), header.message_size()),
            "HRPC: a message for channel {} of call {} from {}", header.channel_code(), header.call_id(), peer());
        if (input_budget_ && input_buffered_ > input_budget_) [[unlikely]] {
            // Past the budget: the transport is not read until the
            // handlers and callers read (input_released()).
            wait_until([&] { return input_buffered_ <= input_budget_ || closed_; });
        }
        return {};
    }

    Expected<void> handle_context_side_stream_message(const MessageHeader& header, Doc&& msg)
    {
        LOGOS_TRY(auto record, expect_record(header, msg));

        auto ii = calls_.find(header.call_id());
        if (ii != calls_.end())
        {
            auto ptr = ii->second.lock();
            if (!ptr.is_null()) {
                return deliver_channel_message(header, ptr->input_channel_impl(header.channel_code()), Message(record));
            }
            else {
                calls_.erase(header.call_id());
            }
        }
        // The call is gone: the message is dropped, and its bytes are the
        // transport's credit again.
        channel_consumed(header.call_id(), header.channel_code(), ChannelSide::CALL, header.message_size());
        return {};
    }

    Expected<void> handle_call_side_stream_message(const MessageHeader& header, Doc&& msg)
    {
        LOGOS_TRY(auto record, expect_record(header, msg));

        auto ctx = context(header.call_id());
        if (!ctx.is_null()) {
            return deliver_channel_message(header, ctx->input_channel_impl(header.channel_code()), Message(record));
        }
        // The context is gone (its handler returned): dropped, as above.
        channel_consumed(header.call_id(), header.channel_code(), ChannelSide::CONTEXT, header.message_size());
        return {};
    }

    Expected<void> handle_call_close_stream(const MessageHeader& header, bool input)
    {
        auto ctx = context(header.call_id());
        if (!ctx.is_null()) {
            if (!ctx->close_channel(input, header.channel_code())) {
                return no_channel_error(header);
            }
        }
        return {};
    }

    Expected<void> handle_context_close_stream(const MessageHeader& header, bool input)
    {
        auto ii = calls_.find(header.call_id());
        if (ii != calls_.end()) {
            auto ptr = ii->second.lock();
            if (!ptr.is_null()) {
                if (!ptr->close_channel(input, header.channel_code())) {
                    return no_channel_error(header);
                }
            }
            if (input) {
                release_call_if_done(header.call_id());
            }
        }
        return {};
    }

    // Erases released calls from calls_ once it has grown to
    // calls_sweep_at_: a call released after its response, with an input
    // channel still open, keeps its entry until a message for it arrives or
    // until this sweep. Amortised over the calls made.
    void sweep_calls()
    {
        if (calls_.size() < calls_sweep_at_) {
            return;
        }
        for (auto ii = calls_.begin(); ii != calls_.end();) {
            if (ii->second.lock().is_null()) {
                ii = calls_.erase(ii);
            }
            else {
                ++ii;
            }
        }
        calls_sweep_at_ = std::max<size_t>(64, 2 * calls_.size());
    }

    Unexpected credit_without_window(const MessageHeader& header) {
        return make_error(ErrorCode::PARSE_ERROR,
            "HRPC: a credit message for channel {} of call {} from {}, whose transport has its own flow control",
            header.channel_code(), header.call_id(), peer());
    }

    Expected<void> credit_output_channel(const MessageHeader& header, const OutputChannelImplPtr& channel)
    {
        if (channel.is_null()) {
            return no_channel_error(header);
        }
        MEMORIA_TRY_VOID_CONTEXT(channel->add_credit(header.credit()),
            "HRPC: a credit for channel {} of call {} from {}", header.channel_code(), header.call_id(), peer());
        return {};
    }

    // Credit for a call's output channel, from the peer's context. A call
    // that has completed is gone, and its window with it.
    Expected<void> handle_context_channel_credit(const MessageHeader& header)
    {
        if (!channel_windows_) [[unlikely]] {
            return credit_without_window(header);
        }
        auto ii = calls_.find(header.call_id());
        if (ii != calls_.end()) {
            auto ptr = ii->second.lock();
            if (!ptr.is_null()) {
                return credit_output_channel(header, ptr->output_channel_impl(header.channel_code()));
            }
        }
        return {};
    }

    // Credit for a context's output channel, from the peer's call.
    Expected<void> handle_call_channel_credit(const MessageHeader& header)
    {
        if (!channel_windows_) [[unlikely]] {
            return credit_without_window(header);
        }
        auto ii = contexts_.find(header.call_id());
        if (ii != contexts_.end()) {
            return credit_output_channel(header, ii->second->output_channel_impl(header.channel_code()));
        }
        return {};
    }

    void handle_cancel_call(const MessageHeader& header)
    {
        auto ii = contexts_.find(header.call_id());
        if (ii != contexts_.end()) {
            ii->second->cancel_call();
        }
    }

    void write_to(const MessageHeader* header, void* data) {
        std::memcpy(data, header, header->header_size());
    }

    Expected<void> send_session_metadata()
    {
        auto meta = ConnectionMetadata::make();
        meta.set_channel_buffer_size(channel_buffer_size_);
        meta.set_features(SESSION_FEATURES);
        if (max_calls_) {
            meta.set_max_concurrent_calls(max_calls_);
        }

        auto sent = send_message(0, meta.doc(), [](MessageHeader& header){
            header.set_message_type(MessageType::SESSION_START);
            header.set_call_id(PROTOCOL_VERSION.value());
        }, true);

        if (!sent) [[unlikely]] {
            return with_context(std::move(sent.error()), "HRPC: starting the session with {}", peer());
        }
        return {};
    }

    Expected<void> handle_return(const MessageHeader& header, Doc&& msg)
    {
        if (call_window_ && calls_out_ > 0) {
            // Every CALL is answered by one RETURN, also when the call was
            // released here. A RETURN for no call of ours lets this side
            // send more than the peer's limit, which the peer holds back.
            calls_out_--;
            wake_waiters();
        }

        auto ii = calls_.find(header.call_id());
        CallImplPtr ptr;
        if (ii != calls_.end()) {
            ptr = ii->second.lock();
            if (ptr.is_null()) {
                calls_.erase(ii);   // released
            }
            else if (ptr->is_completed()) {
                // A second response changes nothing. The call stays
                // registered: its input channels may be open, and their
                // messages, closes and the session's end reach them (M-R6:
                // it was erased, and a fiber in pop() hung for ever).
                ptr = CallImplPtr{};
            }
        }

        auto record = expect_record(header, msg);
        Expected<void> valid = record ? Response(*record).validate() : Expected<void>(std::unexpected(std::move(record.error())));
        if (!valid) [[unlikely]] {
            auto err = with_context(std::move(valid.error()), "HRPC: the response to call {} from {}", header.call_id(), peer());
            Error error = std::move(err);
            if (!ptr.is_null()) {
                ptr->fail(error_copy(error));
            }
            return std::unexpected(std::move(error));
        }

        if (!ptr.is_null()) {
            Response rs(*record);
            if (auto refused = refusal_of(rs)) {
                // The peer drains and did not run the call.
                ptr->fail(make_error(ErrorCode::REFUSED, "HRPC: {} refused call {}: {}",
                                     peer(), header.call_id(), *refused).error());
            }
            else {
                ptr->set_response(rs);
            }
            // Kept while an input channel is open: its data may follow.
            release_call_if_done(header.call_id());
        }
        return {};
    }

    // The description of a response that refuses its call
    // (HrpcErrors::REFUSED); none for another response.
    static std::optional<std::string> refusal_of(const Response& rs)
    {
        if (rs.status_code() != StatusCode::ERROR) {
            return std::nullopt;
        }
        ResponseError error = rs.error();
        if (error.type() != ErrorType::HRPC) {
            return std::nullopt;
        }
        auto code = error.get(HrpcError::CODE);
        if (!code) {
            return std::nullopt;
        }
        auto value = code->as_i64();
        if (!value || *value != static_cast<int64_t>(HrpcErrors::REFUSED)) {
            return std::nullopt;
        }
        return error.description();
    }

    // The peer's SESSION_DRAIN: this side's calls at the limit and above
    // will not be served and fail with REFUSED; the others finish.
    Expected<void> handle_session_drain(const MessageHeader& header)
    {
        if (header.message_size() != header.header_size()) {
            return make_error(ErrorCode::PARSE_ERROR, "HRPC: a session drain from {} has a document", peer());
        }
        if (peer_draining_) {
            // A second one changes nothing.
            return {};
        }
        peer_draining_ = true;
        peer_drain_limit_ = header.call_id();
        // Calls waiting for the limit are refused.
        wake_waiters();

        std::vector<CallID> refused;
        for (auto& [id, weak]: calls_) {
            if (id >= peer_drain_limit_) {
                refused.push_back(id);
            }
        }
        for (CallID id: refused) {
            auto ii = calls_.find(id);
            if (ii == calls_.end()) {
                continue;
            }
            auto ptr = ii->second.lock();
            if (!ptr.is_null() && !ptr->is_completed()) {
                ptr->fail(make_error(ErrorCode::REFUSED,
                    "HRPC: {} drains the session and will not serve call {}", peer(), id).error());
            }
            release_call_if_done(id);
        }

        if (drain_listener_) {
            auto listener = std::move(drain_listener_);
            drain_listener_ = {};
            run_async(std::move(listener));
        }
        maybe_finish_drain();
        return {};
    }

    ContextImplPtr context(CallID id)
    {
        auto ii = contexts_.find(id);
        if (ii != contexts_.end()) {
            return ii->second;
        }
        return {};
    }

    virtual ContextImplPtr make_context(CallID call_id, const EndpointID& endpoint_id, Request rq) = 0;

    // The peer's SESSION_START: the protocol version and the channel buffer
    // size. A second one, or another version, ends the session.
    Expected<void> negotiate(const MessageHeader& header, Doc&& msg)
    {
        if (negotiated_) {
            return make_error(ErrorCode::PARSE_ERROR, "HRPC: a second session start from {}", peer());
        }

        // The version is in the call ID field.
        CallID version = header.call_id();
        if (version != PROTOCOL_VERSION.value()) {
            return make_error(ErrorCode::UNSUPPORTED,
                "HRPC: {} speaks HRPC protocol version {}, this side speaks version {}; the session is refused",
                peer(), version, PROTOCOL_VERSION.value());
        }

        LOGOS_TRY(auto record, expect_record(header, msg));
        ConnectionMetadata meta(record);
        MEMORIA_TRY_VOID_CONTEXT(meta.validate(), "HRPC: in the session start from {}", peer());

        auto buf_size = meta.channel_buffer_size();
        if (buf_size < channel_buffer_size_) {
            channel_buffer_size_ = buf_size;
        }
        peer_features_ = meta.features();
        if (call_window_) {
            peer_max_calls_ = meta.max_concurrent_calls();
        }

        negotiated_ = true;
        notify_negotiated();
        return {};
    }

    Expected<void> invoke_handler(const MessageHeader& header, Doc&& msg)
    {
        LOGOS_TRY(auto record, expect_record(header, msg));
        Request rq(record);
        MEMORIA_TRY_VOID_CONTEXT(rq.validate(), "HRPC: in call {} from {}", header.call_id(), peer());

        CallID call_id = header.call_id();
        if (!context(call_id).is_null()) [[unlikely]] {
            // M-R6: it was dropped without an answer, after its channels
            // were declared again over the running call's.
            return make_error(ErrorCode::PARSE_ERROR,
                "HRPC: {} called with ID {}, which a running call has", peer(), call_id);
        }
        transport_declare_channels(call_id, ChannelSide::CONTEXT, rq.output_channels());

        if (draining_ && call_id >= drain_limit_) {
            // Not run: the caller may retry it elsewhere.
            if (!transport_refuse_call(call_id)) {
                Response rs = Response::error0();
                HrpcError error = rs.set_hrpc_error(HrpcErrors::REFUSED);
                error.set_description("the session drains; the call did not run");
                MEMORIA_TRY_VOID_CONTEXT(send_response(rs, call_id), "HRPC: refusing call {}", call_id);
            }
            return {};
        }
        if (!has_peer_call_ || call_id > max_peer_call_) {
            has_peer_call_ = true;
            max_peer_call_ = call_id;
        }

        if (rq.input_channels() > max_channels_per_call_ || rq.output_channels() > max_channels_per_call_) {
            Response rs = Response::error0();
            HrpcError error = rs.set_hrpc_error(HrpcErrors::LIMIT);
            error.set_description(format_u8("call {} declares {} input and {} output channels; the limit is {} each way",
                                            call_id, rq.input_channels(), rq.output_channels(), max_channels_per_call_));
            MEMORIA_TRY_VOID_CONTEXT(send_response(rs, call_id), "HRPC: answering call {} past the channel limit", call_id);
            return {};
        }

        auto ctx = context(header.call_id());
        if (ctx.is_null())
        {
            auto endpoint_id = header.endpoint_id();
            auto handler = endpoints_->get_handler(endpoint_id);
            if (handler.has_value())
            {
                ctx = make_context(header.call_id(), endpoint_id, rq);
                contexts_[header.call_id()] = ctx;
                if (max_calls_ && running_calls_ >= max_calls_) [[unlikely]] {
                    // The peer did not wait for its limit. The call waits
                    // here and the read loop stops until a handler
                    // finishes: TCP's flow control holds the peer back.
                    if (parked_) {
                        panic("HRPC: a second call of {} parked; the read loop reads none while one is", peer());
                    }
                    parked_ = ParkedCall{handler.value(), ctx, header.call_id()};
                    return {};
                }
                run_handler(handler.value(), ctx, header.call_id());
            }
            else {
                Response rs = Response::error0();
                HrpcError error = rs.set_hrpc_error(HrpcErrors::INVALID_ENDPOINT);
                error.set_endpoint_id(endpoint_id);
                error.set_description(
                    format_u8("Invalid endpoin: {}", endpoint_id)
                );
                MEMORIA_TRY_VOID_CONTEXT(send_response(rs, header.call_id()),
                    "HRPC: answering call {} to a missing endpoint", header.call_id());
            }
        }
        return {};
    }


    struct CtxCleaner {
        PoolSharedPtr<HRPCSessionBase> session;
        CallID call_id;

        ~CtxCleaner() {
            session->contexts_.erase(call_id);
            session->maybe_finish_drain();
        }
    };
    friend struct CtxCleaner;

    void run_handler(RequestHandlerFn handler, const ContextImplPtr& ctx, CallID call_id)
    {
        // Counted here, not in the fiber: the next CALL may be read before
        // the fiber starts.
        running_calls_++;
        run_async([=, this](){
            CtxCleaner cleaner{self(), call_id};
            HandlerSlot slot(this);
            Response rs = detail::run_request_handler(handler, ctx);
            // Every output channel ends with the handler, so that the
            // caller's input channels end and its call is released.
            ctx->finish_output_channels();
            slot.release();
            // When the session has ended there is no one to answer; when the
            // transport failed, handle_messages() reports it.
            (void)send_response(rs, call_id);
        });
    }

    Expected<void> send_response(Response rs, CallID call_id)
    {
        LOGOS_TRY_VOID(send_message(rs.doc(), [&](MessageHeader& header){
            header.set_message_type(MessageType::RETURN);
            header.set_call_id(call_id);
        }));
        return {};
    }
};

}
