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

#include <logos/writ/document.hpp>
#include <logos/writ/view.hpp>
#include <logos/writ/clone.hpp>

#include <memoria/core/error.hpp>
#include <memoria/core/tools/writ_datatypes.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

// HRPC messages are Writ documents whose root is a tiny map (a record). A record
// views its document and keeps it alive; new parts of a record are made in the
// same document.
//
// Writ reports failures as values. Building a record fails only for a
// programming error (more fields than the record's capacity) or out of
// memory, so the writers terminate on a Writ error (writ_must).
//
// A record that came from the peer is validated when its message is received
// (the static validate() of each record type, called by the session): the
// fields HRPC itself reads are present where required and of the right kind,
// or the message is malformed (ErrorCode::PARSE_ERROR). After validation the
// readers of those fields do not fail. The fields of a call's parameters are
// the application's: their readers return Expected.

namespace memoria::hrpc {

using Doc         = logos::writ::WritCtr;
using Object      = logos::writ::Object;
using MaybeObject = logos::writ::MaybeObject;
using TinyMap     = logos::writ::TinyMapView;

namespace detail {

// A Writ operation on a document HRPC builds itself: an error is a
// programming error or out of memory, and terminates.
template <typename T>
T writ_must(logos::expected<T>&& r, const char* what)
{
    if (!r) [[unlikely]] {
        panic("HRPC: Writ failure in {}: {}", what, r.error());
    }
    return std::move(*r);
}

inline void writ_must(logos::expected<void>&& r, const char* what)
{
    if (!r) [[unlikely]] {
        panic("HRPC: Writ failure in {}: {}", what, r.error());
    }
}

inline uint8_t key(NamedCode code) {
    return static_cast<uint8_t>(code.code());
}

// A Writ tiny map has a fixed capacity, given at creation; a record type
// states its field count (FIELDS) and its maps are made that large.

// A fresh document whose root is a fresh tiny map of `fields` capacity.
inline TinyMap make_root_record(uint64_t fields) {
    auto doc = writ_must(Doc::make(), "make document");
    return writ_must(doc.make_root_tiny_map(fields), "make record");
}

// The document a view lives in.
inline Doc doc_of(const TinyMap& map) {
    return Doc(map.holder());
}

// A fresh tiny map of `fields` capacity in `map`'s document (not yet reachable).
inline TinyMap make_tiny_map_in(const TinyMap& map, uint64_t fields) {
    return writ_must(doc_of(map).make_tiny_map_view(fields), "make record");
}

// Puts a C++ value under `k` by its kind: strings, booleans, integers, floats,
// Writ values and records. The value is made in `map`'s document.
template <typename T>
void put_value(TinyMap& map, uint8_t k, T&& value)
{
    using V = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<V, bool>) {
        writ_must(map.put_bool(k, value), "put");
    }
    else if constexpr (std::is_integral_v<V> && std::is_signed_v<V>) {
        writ_must(map.put_i64(k, static_cast<int64_t>(value)), "put");
    }
    else if constexpr (std::is_integral_v<V>) {
        writ_must(map.put_u64(k, static_cast<uint64_t>(value)), "put");
    }
    else if constexpr (std::is_floating_point_v<V>) {
        writ_must(map.put_f64(k, static_cast<double>(value)), "put");
    }
    else if constexpr (std::is_convertible_v<const V&, std::string_view>) {
        writ_must(map.put_str(k, std::string_view(value)), "put");
    }
    else if constexpr (std::is_same_v<V, U8String> || std::is_same_v<V, U8StringView>) {
        writ_must(map.put_str(k, std::string_view(value.data(), value.size())), "put");
    }
    else if constexpr (std::is_same_v<V, Object>) {
        writ_must(map.put(k, value.tagged()), "put");
    }
    else if constexpr (std::is_same_v<V, logos::writ::AnyVal>) {
        writ_must(map.put(k, value), "put");
    }
    else if constexpr (std::is_base_of_v<logos::writ::TinyObjectBase, V>) {
        writ_must(map.put(k, value.object().to_anyval()), "put");
    }
    else {
        static_assert(sizeof(V) == 0, "HRPC: no Writ form for this value type");
    }
}

// The value of field `code`; ErrorCode::PARSE_ERROR when it is absent.
inline Expected<Object> expect(const logos::writ::TinyObjectBase& rec, NamedCode code)
{
    auto v = rec.get(key(code));
    if (!v) {
        return make_error(ErrorCode::PARSE_ERROR, "HRPC: required field '{}' is absent", code.name());
    }
    return *v;
}

inline Expected<int64_t> expect_i64(const logos::writ::TinyObjectBase& rec, NamedCode code)
{
    LOGOS_TRY(auto obj, expect(rec, code));
    auto v = obj.as_i64();
    if (!v) {
        return make_error(ErrorCode::PARSE_ERROR, "HRPC: field '{}' is not an integer", code.name());
    }
    return *v;
}

inline Expected<std::string> expect_str(const logos::writ::TinyObjectBase& rec, NamedCode code)
{
    LOGOS_TRY(auto obj, expect(rec, code));
    auto v = obj.as_str();
    if (!v) {
        return make_error(ErrorCode::PARSE_ERROR, "HRPC: field '{}' is not a string", code.name());
    }
    return std::string(*v);
}

// Readers of validated fields: the value, or `dflt` when the field is absent.
// Validation has checked the kind of a present field; a field of another
// kind here is a record this side built wrong, and terminates.
inline int64_t i64_or(const logos::writ::TinyObjectBase& rec, NamedCode code, int64_t dflt)
{
    auto v = rec.get(key(code));
    if (!v) {
        return dflt;
    }
    auto i = v->as_i64();
    if (!i) {
        panic("HRPC: field '{}' of a validated record is not an integer", code.name());
    }
    return *i;
}

inline std::string str_or(const logos::writ::TinyObjectBase& rec, NamedCode code, std::string_view dflt)
{
    auto v = rec.get(key(code));
    if (!v) {
        return std::string(dflt);
    }
    auto str = v->as_str();
    if (!str) {
        panic("HRPC: field '{}' of a validated record is not a string", code.name());
    }
    return std::string(*str);
}

// Validation of a received record's field: present when `required`, and of
// the kind.
enum class FieldKind { INT, STR, MAP };

inline Expected<void> check_field(const logos::writ::TinyObjectBase& rec, NamedCode code, FieldKind kind, bool required)
{
    auto v = rec.get(key(code));
    if (!v) {
        if (required) {
            return make_error(ErrorCode::PARSE_ERROR, "HRPC: required field '{}' is absent", code.name());
        }
        return {};
    }

    bool ok = false;
    const char* name = "";
    switch (kind) {
        case FieldKind::INT: ok = v->as_i64().has_value(); name = "an integer"; break;
        case FieldKind::STR: ok = v->is_string(); name = "a string"; break;
        case FieldKind::MAP: ok = v->is_tiny_map(); name = "a record"; break;
    }
    if (!ok) {
        return make_error(ErrorCode::PARSE_ERROR, "HRPC: field '{}' is not {}", code.name(), name);
    }
    return {};
}

// An integer field, when present, in [lo, hi].
inline Expected<void> check_int_range(const logos::writ::TinyObjectBase& rec, NamedCode code, bool required, int64_t lo, int64_t hi)
{
    LOGOS_TRY_VOID(check_field(rec, code, FieldKind::INT, required));
    if (auto v = rec.get(key(code))) {
        int64_t i = *v->as_i64();
        if (i < lo || i > hi) {
            return make_error(ErrorCode::PARSE_ERROR, "HRPC: field '{}' is {}, outside [{}, {}]", code.name(), i, lo, hi);
        }
    }
    return {};
}

// A copy of the record's document holding only what the record reaches.
inline TinyMap compactify(const TinyMap& map) {
    auto doc = doc_of(map);
    auto c = writ_must(logos::writ::compactify(doc), "compactify");
    return c.root_object().as_tiny_map();
}

}

// A record of typed fields over a tiny map: the base of HRPC's schema types.
class Record: public logos::writ::TinyObjectBase {
public:
    Record() noexcept = default;
    explicit Record(TinyMap map) noexcept:
        logos::writ::TinyObjectBase(std::move(map))
    {}

    // The value of field `code`; ErrorCode::PARSE_ERROR when it is absent.
    Expected<Object> expect(NamedCode code) const {
        return detail::expect(*this, code);
    }

    MaybeObject get(NamedCode code) const {
        return logos::writ::TinyObjectBase::get(detail::key(code));
    }

    template <typename T>
    void put(NamedCode code, T&& value) {
        detail::put_value(object_, detail::key(code), std::forward<T>(value));
    }

    // The document this record lives in.
    Doc doc() const {
        return detail::doc_of(object_);
    }
};

// A call's parameters: a record of the caller's own fields.
class Parameters: public Record {
public:
    static constexpr uint64_t FIELDS = 16;
    using Record::Record;

    // The parameter's value; ErrorCode::PARSE_ERROR when it is absent or of
    // another kind.
    Expected<int64_t> expect_i64(NamedCode code) const { return detail::expect_i64(*this, code); }
    Expected<std::string> expect_str(NamedCode code) const { return detail::expect_str(*this, code); }
};

struct Request: public Record {
    static constexpr NamedCode PARAMETERS               = NamedCode(1, "parameters");
    static constexpr NamedCode INPUT_CHANNELS           = NamedCode(2, "input_channels");
    static constexpr NamedCode OUTPUT_CHANNELS          = NamedCode(3, "output_channels");
    static constexpr NamedCode METADATA                 = NamedCode(4, "metadata");
    static constexpr uint64_t  FIELDS                   = 4;

public:
    Request() {}

    explicit Request(TinyMap object):
        Record(std::move(object))
    {}

    // The call's parameters; ErrorCode::PARSE_ERROR when the request has none.
    Expected<Parameters> parameters() const {
        LOGOS_TRY(auto obj, expect(PARAMETERS));
        return Parameters(obj.as_tiny_map());
    }

    ChannelCode input_channels() const {
        return static_cast<ChannelCode>(detail::i64_or(*this, INPUT_CHANNELS, 0));
    }

    ChannelCode output_channels() const {
        return static_cast<ChannelCode>(detail::i64_or(*this, OUTPUT_CHANNELS, 0));
    }

    // A received request: the parameters, when present, are a record; the
    // channel counts, when present, are channel codes.
    Expected<void> validate() const {
        LOGOS_TRY_VOID(detail::check_field(*this, PARAMETERS, detail::FieldKind::MAP, false));
        LOGOS_TRY_VOID(detail::check_int_range(*this, INPUT_CHANNELS, false, 0, UINT16_MAX));
        LOGOS_TRY_VOID(detail::check_int_range(*this, OUTPUT_CHANNELS, false, 0, UINT16_MAX));
        return {};
    }

    MaybeObject metadata() const {
        return get(METADATA);
    }

    void set_metadata(const Object& metadata) {
        put(METADATA, metadata);
    }

    void set_parameters(const Parameters& params) {
        put(PARAMETERS, params);
    }

    // Puts one parameter, making the parameters map on first use.
    template <typename T>
    void set_parameter(NamedCode name, T&& param)
    {
        Parameters params;
        if (auto obj = get(PARAMETERS)) {
            params = Parameters(obj->as_tiny_map());
        }
        else {
            params = Parameters(detail::make_tiny_map_in(object_, Parameters::FIELDS));
            put(PARAMETERS, params);
        }
        params.put(name, std::forward<T>(param));
    }

    void set_input_channels(ChannelCode num) {
        put(INPUT_CHANNELS, num);
    }

    void set_output_channels(ChannelCode num) {
        put(OUTPUT_CHANNELS, num);
    }

    static Request make() {
        return Request(detail::make_root_record(FIELDS));
    }

    Request compactify() const {
        return Request(detail::compactify(object_));
    }
};


enum class ErrorType: uint32_t {
    MEMORIA, HRPC, BOOST, CXX_STD, CXX_SYSTEM, UNKNOWN
};

class ResponseError;

class ResponseError: public Record {
public:
    static constexpr NamedCode TYPE         = NamedCode(1, "type");
    static constexpr NamedCode DESCRIPTION  = NamedCode(2, "description");
    static constexpr uint64_t  FIELDS       = 2;

public:
    ResponseError() {}

    explicit ResponseError(TinyMap object):
        Record(std::move(object))
    {}

    ErrorType type() const {
        return (ErrorType)detail::i64_or(*this, TYPE, (int64_t)ErrorType::UNKNOWN);
    }

    // The description; empty when the error has none.
    std::string description() const {
        return detail::str_or(*this, DESCRIPTION, "");
    }

    // The error as a Memoria error: the code the peer sent (ErrorType::MEMORIA),
    // or ErrorCode::INTERNAL, and the peer's description.
    Unexpected to_error() const;

    // A received error record (validated by Response::validate()).
    Expected<void> validate() const;

    void set_type(ErrorType type) {
        put(TYPE, (uint32_t)type);
    }

    void set_description(U8StringView descr) {
        put(DESCRIPTION, descr);
    }
};


class CxxSystemError: public ResponseError {
public:
    static constexpr NamedCode CODE                 = NamedCode(3, "code");
    static constexpr NamedCode MESSAGE              = NamedCode(4, "message");
    static constexpr NamedCode CATEGORY             = NamedCode(5, "category");
    static constexpr NamedCode CONDITION_CODE       = NamedCode(6, "condition_code");
    static constexpr NamedCode CONDITION_MESSAGE    = NamedCode(7, "condition_message");
    static constexpr NamedCode CONDITION_CATEGORY   = NamedCode(8, "condition_category");
    static constexpr uint64_t  FIELDS               = 8;

public:
    CxxSystemError() {}

    explicit CxxSystemError(TinyMap object):
        ResponseError(std::move(object))
    {}

    CxxSystemError(TinyMap object, const std::system_error& err):
        ResponseError(std::move(object))
    {
        set_type(ErrorType::CXX_SYSTEM);
        set_description(err.what());
        set_code(err.code().value());
        set_message(err.code().message());
        set_categorty(err.code().category().name());
        set_condition_code(err.code().default_error_condition().value());
        set_condition_message(err.code().default_error_condition().message());
        set_condition_categorty(err.code().default_error_condition().category().name());
    }

    int32_t code() const {
        return (int32_t)detail::i64_or(*this, CODE, 0);
    }

    std::string message() const {
        return detail::str_or(*this, MESSAGE, "");
    }

    std::string category() const {
        return detail::str_or(*this, CATEGORY, "");
    }

    int32_t condition_code() const {
        return (int32_t)detail::i64_or(*this, CONDITION_CODE, 0);
    }

    std::string condition_message() const {
        return detail::str_or(*this, CONDITION_MESSAGE, "");
    }

    std::string condition_category() const {
        return detail::str_or(*this, CONDITION_CATEGORY, "");
    }

    Expected<void> validate() const {
        LOGOS_TRY_VOID(detail::check_field(*this, CODE, detail::FieldKind::INT, false));
        LOGOS_TRY_VOID(detail::check_field(*this, MESSAGE, detail::FieldKind::STR, false));
        LOGOS_TRY_VOID(detail::check_field(*this, CATEGORY, detail::FieldKind::STR, false));
        LOGOS_TRY_VOID(detail::check_field(*this, CONDITION_CODE, detail::FieldKind::INT, false));
        LOGOS_TRY_VOID(detail::check_field(*this, CONDITION_MESSAGE, detail::FieldKind::STR, false));
        LOGOS_TRY_VOID(detail::check_field(*this, CONDITION_CATEGORY, detail::FieldKind::STR, false));
        return {};
    }

    void set_code(int32_t code) {
        put(CODE, code);
    }

    void set_message(U8StringView msg) {
        put(MESSAGE, msg);
    }

    void set_categorty(U8StringView cat) {
        put(CATEGORY, cat);
    }

    void set_condition_code(int32_t code) {
        put(CONDITION_CODE, code);
    }

    void set_condition_message(U8StringView txt) {
        put(CONDITION_MESSAGE, txt);
    }

    void set_condition_categorty(U8StringView cat) {
        put(CONDITION_CATEGORY, cat);
    }
};

enum class HrpcErrors: int32_t {
    INVALID_ENDPOINT,
    OTHER,
    // The call was not run: its server drains (SESSION_DRAIN). The caller's
    // session turns this response into ErrorCode::REFUSED; the call may be
    // retried elsewhere.
    REFUSED,
    // The call was not run: it is past a limit of the callee's session
    // (more channels than ProtocolConfig::max_channels_per_call()).
    LIMIT
};


class HrpcError: public ResponseError {
public:
    static constexpr NamedCode CODE = NamedCode(3, "code");
    static constexpr NamedCode ENDPOINT_ID = NamedCode(4, "endpoint_id");
    static constexpr uint64_t  FIELDS = 4;

    HrpcError() {}

    explicit HrpcError(TinyMap object):
        ResponseError(std::move(object))
    {}

    HrpcErrors code() const {
        return (HrpcErrors)detail::i64_or(*this, CODE, (int64_t)HrpcErrors::OTHER);
    }

    Expected<void> validate() const {
        return detail::check_field(*this, CODE, detail::FieldKind::INT, false);
    }

    // A Writ user datatype value (core/tools/writ_datatypes.hpp, ADR 0062 R11g).
    Optional<EndpointID> endpoint_id() const
    {
        auto obj = get(ENDPOINT_ID);
        if (obj) {
            if (auto id = writ_as_uid256(obj->tagged())) {
                return *id;
            }
        }
        return {};
    }

    void set_code(HrpcErrors code) {
        put(CODE, (int32_t)code);
    }

    void set_endpoint_id(const EndpointID& endpoint_id) {
        put(ENDPOINT_ID, detail::writ_must(writ_uid256(detail::doc_of(object_).arena(), endpoint_id), "put endpoint id"));
    }
};

// An error a handler returned (ErrorType::MEMORIA): its description is the
// error's one-line chain, its code the Memoria error code. A peer that does
// not send the code (before the error model) is read as ErrorCode::INTERNAL.
class MemoriaError: public ResponseError {
public:
    static constexpr NamedCode CODE   = NamedCode(3, "code");
    static constexpr uint64_t  FIELDS = 3;

    MemoriaError() {}

    explicit MemoriaError(TinyMap object):
        ResponseError(std::move(object))
    {}

    ErrorCode code() const {
        auto v = get(CODE);
        if (v) {
            if (auto c = v->as_u64(); c && is_memoria_code(*c)) {
                return static_cast<ErrorCode>(*c);
            }
        }
        return ErrorCode::INTERNAL;
    }

    void set_code(ErrorCode code) {
        put(CODE, static_cast<uint64_t>(code));
    }

    Expected<void> validate() const {
        return detail::check_field(*this, CODE, detail::FieldKind::INT, false);
    }
};

inline Expected<void> ResponseError::validate() const
{
    LOGOS_TRY_VOID(detail::check_int_range(*this, TYPE, true, 0, (int64_t)ErrorType::UNKNOWN));
    LOGOS_TRY_VOID(detail::check_field(*this, DESCRIPTION, detail::FieldKind::STR, false));
    switch (type()) {
        case ErrorType::MEMORIA:    return MemoriaError(object_).validate();
        case ErrorType::CXX_SYSTEM: return CxxSystemError(object_).validate();
        case ErrorType::HRPC:       return HrpcError(object_).validate();
        default: return {};
    }
}

inline Unexpected ResponseError::to_error() const
{
    ErrorCode code = type() == ErrorType::MEMORIA ? MemoriaError(object_).code() : ErrorCode::INTERNAL;
    return make_error(code, "HRPC: the call failed at the peer: {}", description());
}

enum class StatusCode: uint32_t {
    OK = 0, ERROR
};


struct Response: public Record {
    static constexpr NamedCode RESULT       = NamedCode(1, "result");
    static constexpr NamedCode STATUS_CODE  = NamedCode(2, "status_code");
    static constexpr NamedCode ERROR        = NamedCode(3, "error");
    static constexpr uint64_t  FIELDS       = 3;

public:
    Response() {}

    explicit Response(TinyMap object):
        Record(std::move(object))
    {}

    MaybeObject result() const {
        return get(RESULT);
    }

    StatusCode status_code() const {
        return (StatusCode)detail::i64_or(*this, STATUS_CODE, (int64_t)StatusCode::ERROR);
    }

    // The error of a response with StatusCode::ERROR. Reading the error of a
    // response that has none is a programming error.
    ResponseError error() const {
        auto obj = get(ERROR);
        if (!obj) {
            panic("HRPC: reading the error of a response that has none");
        }
        return ResponseError(obj->as_tiny_map());
    }

    // A received response: a status code; an error record when the status is
    // StatusCode::ERROR.
    Expected<void> validate() const {
        LOGOS_TRY_VOID(detail::check_int_range(*this, STATUS_CODE, true, 0, (int64_t)StatusCode::ERROR));
        bool is_error = status_code() == StatusCode::ERROR;
        LOGOS_TRY_VOID(detail::check_field(*this, ERROR, detail::FieldKind::MAP, is_error));
        if (auto obj = get(ERROR)) {
            MEMORIA_TRY_VOID_CONTEXT(ResponseError(obj->as_tiny_map()).validate(), "HRPC: in the error of a response");
        }
        return {};
    }

    void set_status_code(StatusCode code) {
        put(STATUS_CODE, (uint32_t)code);
    }

    template <typename T>
    void set_result(T&& result) {
        put(RESULT, std::forward<T>(result));
    }

    void set_error(const ResponseError& error) {
        put(ERROR, error);
    }

    ResponseError set_error()
    {
        ResponseError error(detail::make_tiny_map_in(object_, ResponseError::FIELDS));
        put(ERROR, error);
        return error;
    }

    ResponseError set_error(ErrorType type)
    {
        ResponseError error = set_error();
        error.set_type(type);
        return error;
    }

    ResponseError set_error(ErrorType type, U8StringView descr)
    {
        ResponseError error = set_error(type);
        error.set_description(descr);
        return error;
    }

    CxxSystemError set_system_error()
    {
        CxxSystemError error(detail::make_tiny_map_in(object_, CxxSystemError::FIELDS));
        error.set_type(ErrorType::CXX_SYSTEM);
        put(ERROR, error);
        return error;
    }

    CxxSystemError set_error(const std::system_error& err)
    {
        CxxSystemError error(detail::make_tiny_map_in(object_, CxxSystemError::FIELDS), err);
        put(ERROR, error);
        return error;
    }

    HrpcError set_hrpc_error(HrpcErrors code)
    {
        HrpcError error(detail::make_tiny_map_in(object_, HrpcError::FIELDS));
        error.set_type(ErrorType::HRPC);
        error.set_code(code);
        put(ERROR, error);
        return error;
    }

    HrpcError set_hrpc_error(HrpcErrors code, U8StringView descr)
    {
        auto error = set_hrpc_error(code);
        error.set_description(descr);
        return error;
    }

    // An error a handler returned: ErrorType::MEMORIA with the error's code
    // and its one-line chain as the description.
    MemoriaError set_error(const Error& err)
    {
        MemoriaError error(detail::make_tiny_map_in(object_, MemoriaError::FIELDS));
        error.set_type(ErrorType::MEMORIA);
        error.set_description(memoria::to_string(err));
        error.set_code(error_code(err));
        put(ERROR, error);
        return error;
    }

    static Response error_of(const Error& err)
    {
        auto rs = error0();
        rs.set_error(err);
        return rs;
    }

    static Response make_empty() {
        return Response(detail::make_root_record(FIELDS));
    }

    static Response ok()
    {
        auto rs = make_empty();
        rs.set_status_code(StatusCode::OK);
        return rs;
    }

    template <typename T>
    static Response ok(T&& value)
    {
        auto rs = ok();
        rs.set_result(std::forward<T>(value));
        return rs;
    }

    static Response error0()
    {
        auto rs = make_empty();
        rs.set_status_code(StatusCode::ERROR);
        return rs;
    }

    Response compactify() const {
        return Response(detail::compactify(object_));
    }
};


class Message: public Record {
public:
    static constexpr NamedCode DATA       = NamedCode(1, "data");
    static constexpr NamedCode METADATA   = NamedCode(2, "metadata");
    static constexpr uint64_t  FIELDS     = 2;

    Message() {}

    explicit Message(TinyMap object):
        Record(std::move(object))
    {}

    MaybeObject metadata() const {
        return get(METADATA);
    }

    template <typename T>
    void set_metadata(T&& meta) {
        put(METADATA, std::forward<T>(meta));
    }

    MaybeObject data() const {
        return get(DATA);
    }

    template <typename T>
    void set_data(T&& data) {
        put(DATA, std::forward<T>(data));
    }

    U8String to_pretty_string() const {
        return U8String(logos::writ::TinyObjectBase::to_pretty_string());
    }

    Message compactify() const {
        return Message(detail::compactify(object_));
    }

    static Message empty() {
        return Message(detail::make_root_record(FIELDS));
    }
};


struct ProtocolConfigDefaults {
    // A channel's flow-control window: the framed bytes a sender may have in
    // flight before it waits for credit (docs/hrpc-quic.md, "Decisions", 1).
    // The session uses the smaller of the two sides' sizes;
    // ProtocolConfig::set_channel_buffer_size() sets this side's.
    static constexpr uint64_t CHANNEL_BUFFER_SIZE = 64 * 1024;
    // The channels a peer's call may declare in each direction; a call that
    // declares more is answered with HrpcErrors::LIMIT without running.
    static constexpr uint64_t MAX_CHANNELS_PER_CALL = 16;
    // The largest message accepted from the peer, header included (at most
    // MESSAGE_SIZE_LIMIT); a larger size field ends the session with
    // PARSE_ERROR.
    static constexpr uint64_t MAX_MESSAGE_BYTES = 64 * 1024 * 1024;
    // A message that has begun and gets no byte for this long, while the
    // peer may send, ends the connection (TCP) or its stream (QUIC).
    static constexpr uint64_t MESSAGE_TIMEOUT_MS = 10'000;
    // A write in progress that moves no byte for this long, because the peer
    // does not read, closes the connection (TCP; QUIC has its own,
    // QuicSessionOptions::write_timeout).
    static constexpr uint64_t WRITE_TIMEOUT_MS = 30'000;
    // The peer's calls this side runs at once, on a transport without call
    // credit of its own (TCP, HTTP/2, HTTP/3; QUIC has stream credit): sent
    // to the peer in SESSION_START, which then waits in call() at that many
    // calls without a response (docs/hrpc-quic.md, "Calls in flight on
    // TCP").
    static constexpr uint64_t MAX_CONCURRENT_CALLS = 100;
    // The bytes of the peer's channel messages a session holds that its
    // handlers and callers have not read: past it, the session reads no
    // more from the transport until they do (M-R20, M-R6's open item: the
    // windows bounded each channel, nothing the session). One message may
    // pass it, so a message up to MAX_MESSAGE_BYTES always arrives.
    static constexpr uint64_t MAX_SESSION_INPUT_BYTES = 256 * 1024 * 1024;
};

class ConnectionMetadata: public Record {
public:
    static constexpr NamedCode CHANNEL_BUFFER_SIZE = NamedCode(1, "channel_buffer_size");
    // SessionFeatures bits; a peer without the field has none.
    static constexpr NamedCode FEATURES = NamedCode(2, "features");
    // The calls of the peer this side runs at once; the peer waits in call()
    // while it has that many without a response. Absent: no limit is asked
    // (a peer from before it, or a transport with call credit of its own).
    static constexpr NamedCode MAX_CONCURRENT_CALLS = NamedCode(3, "max_concurrent_calls");
    static constexpr uint64_t  FIELDS = 3;

    ConnectionMetadata() {}

    explicit ConnectionMetadata(TinyMap object):
        Record(std::move(object))
    {}

    uint64_t channel_buffer_size() const {
        return (uint64_t)detail::i64_or(*this, CHANNEL_BUFFER_SIZE, ProtocolConfigDefaults::CHANNEL_BUFFER_SIZE);
    }

    uint64_t features() const {
        return (uint64_t)detail::i64_or(*this, FEATURES, 0);
    }

    // 0 when absent: no limit.
    uint64_t max_concurrent_calls() const {
        return (uint64_t)detail::i64_or(*this, MAX_CONCURRENT_CALLS, 0);
    }

    // A received session start: a channel buffer size of at least one byte;
    // features, when present, a non-negative integer (unknown bits are
    // ignored); the call limit, when present, at least one.
    Expected<void> validate() const {
        LOGOS_TRY_VOID(detail::check_int_range(*this, CHANNEL_BUFFER_SIZE, true, 1, INT64_MAX));
        LOGOS_TRY_VOID(detail::check_int_range(*this, FEATURES, false, 0, INT64_MAX));
        return detail::check_int_range(*this, MAX_CONCURRENT_CALLS, false, 1, INT64_MAX);
    }

    void set_max_concurrent_calls(uint64_t count) {
        put(MAX_CONCURRENT_CALLS, count);
    }

    void set_channel_buffer_size(uint64_t size) {
        put(CHANNEL_BUFFER_SIZE, size);
    }

    void set_features(uint64_t features) {
        put(FEATURES, features);
    }

    static ConnectionMetadata make() {
        return ConnectionMetadata(detail::make_root_record(FIELDS));
    }
};


class ProtocolConfig: public Record {
public:
    static constexpr NamedCode CHANNEL_BUFFER_SIZE = NamedCode(1, "channel_buffer_size");
    static constexpr uint64_t  CHANNEL_BUFFER_SIZE_DEFAULT = ProtocolConfigDefaults::CHANNEL_BUFFER_SIZE;

    ProtocolConfig() {}

    explicit ProtocolConfig(TinyMap map):
        Record(std::move(map))
    {}

    uint64_t channel_buffer_size() const
    {
        auto val = get(CHANNEL_BUFFER_SIZE);
        if (val) {
            if (auto v = val->as_u64()) return *v;
        }
        return CHANNEL_BUFFER_SIZE_DEFAULT;
    }

    void set_channel_buffer_size(uint64_t size) {
        put(CHANNEL_BUFFER_SIZE, size);
    }

    // ProtocolConfigDefaults::MAX_CHANNELS_PER_CALL.
    uint64_t max_channels_per_call() const {
        return u64_or(MAX_CHANNELS_PER_CALL, ProtocolConfigDefaults::MAX_CHANNELS_PER_CALL);
    }

    void set_max_channels_per_call(uint64_t count) {
        put(MAX_CHANNELS_PER_CALL, count);
    }

    // ProtocolConfigDefaults::MAX_MESSAGE_BYTES, never above
    // MESSAGE_SIZE_LIMIT.
    uint64_t max_message_bytes() const {
        return std::min<uint64_t>(u64_or(MAX_MESSAGE_BYTES, ProtocolConfigDefaults::MAX_MESSAGE_BYTES), MESSAGE_SIZE_LIMIT);
    }

    void set_max_message_bytes(uint64_t bytes) {
        put(MAX_MESSAGE_BYTES, bytes);
    }

    // ProtocolConfigDefaults::MESSAGE_TIMEOUT_MS; 0 turns it off.
    std::chrono::milliseconds message_timeout() const {
        return std::chrono::milliseconds(u64_or(MESSAGE_TIMEOUT, ProtocolConfigDefaults::MESSAGE_TIMEOUT_MS));
    }

    void set_message_timeout(std::chrono::milliseconds timeout) {
        put(MESSAGE_TIMEOUT, static_cast<uint64_t>(timeout.count()));
    }

    // ProtocolConfigDefaults::WRITE_TIMEOUT_MS; 0 turns it off.
    std::chrono::milliseconds write_timeout() const {
        return std::chrono::milliseconds(u64_or(WRITE_TIMEOUT, ProtocolConfigDefaults::WRITE_TIMEOUT_MS));
    }

    void set_write_timeout(std::chrono::milliseconds timeout) {
        put(WRITE_TIMEOUT, static_cast<uint64_t>(timeout.count()));
    }

    // ProtocolConfigDefaults::MAX_CONCURRENT_CALLS; 0: no limit, none is
    // sent to the peer. Not used on a transport with call credit of its own.
    uint64_t max_concurrent_calls() const {
        return u64_or(MAX_CONCURRENT_CALLS, ProtocolConfigDefaults::MAX_CONCURRENT_CALLS);
    }

    void set_max_concurrent_calls(uint64_t count) {
        put(MAX_CONCURRENT_CALLS, count);
    }

    // ProtocolConfigDefaults::MAX_SESSION_INPUT_BYTES; 0: no limit.
    uint64_t max_session_input_bytes() const {
        return u64_or(MAX_SESSION_INPUT_BYTES, ProtocolConfigDefaults::MAX_SESSION_INPUT_BYTES);
    }

    void set_max_session_input_bytes(uint64_t bytes) {
        put(MAX_SESSION_INPUT_BYTES, bytes);
    }

private:
    static constexpr NamedCode MAX_CHANNELS_PER_CALL = NamedCode(4, "max_channels_per_call");
    static constexpr NamedCode MAX_MESSAGE_BYTES     = NamedCode(5, "max_message_bytes");
    static constexpr NamedCode MESSAGE_TIMEOUT       = NamedCode(6, "message_timeout_ms");
    static constexpr NamedCode WRITE_TIMEOUT         = NamedCode(7, "write_timeout_ms");
    static constexpr NamedCode MAX_CONCURRENT_CALLS  = NamedCode(8, "max_concurrent_calls");
    static constexpr NamedCode MAX_SESSION_INPUT_BYTES = NamedCode(9, "max_session_input_bytes");

    uint64_t u64_or(NamedCode code, uint64_t dflt) const
    {
        auto val = get(code);
        if (val) {
            if (auto v = val->as_u64()) return *v;
        }
        return dflt;
    }
};

class TCPProtocolConfig: public ProtocolConfig {
public:
    static constexpr NamedCode      HOST = NamedCode(2, "host");
    static constexpr U8StringView   HOST_DEFAULT = "127.0.0.1";

    static constexpr NamedCode      PORT = NamedCode(3, "port");
    static constexpr uint16_t       PORT_DEFAULT = 3145;
    // Room for every field of ProtocolConfig too (codes 1 to 9): a record's
    // capacity is fixed when it is made.
    static constexpr uint64_t       FIELDS = 9;

    TCPProtocolConfig() {}

    explicit TCPProtocolConfig(TinyMap map):
        ProtocolConfig(std::move(map))
    {}

    U8String host() const
    {
        auto val = get(HOST);
        if (val) {
            if (auto s = val->as_str()) return U8String(*s);
        }
        return HOST_DEFAULT;
    }

    void set_host(U8StringView value) {
        put(HOST, value);
    }

    uint16_t port() const
    {
        auto val = get(PORT);
        if (val) {
            if (auto v = val->as_u64()) return (uint16_t)*v;
        }
        return PORT_DEFAULT;
    }

    void set_port(uint16_t value) {
        put(PORT, value);
    }
};


class TCPClientSocketConfig: public TCPProtocolConfig {
public:
    TCPClientSocketConfig() {}

    explicit TCPClientSocketConfig(TinyMap map):
        TCPProtocolConfig(std::move(map))
    {}

    static TCPClientSocketConfig of_host(U8StringView host, uint16_t port = TCPProtocolConfig::PORT_DEFAULT) {
        TCPClientSocketConfig cfg(detail::make_root_record(FIELDS));
        cfg.set_host(host);
        cfg.set_port(port);
        return cfg;
    }
};

class TCPServerSocketConfig: public TCPProtocolConfig {
public:
    TCPServerSocketConfig() {}

    explicit TCPServerSocketConfig(TinyMap map):
        TCPProtocolConfig(std::move(map))
    {}

    static TCPServerSocketConfig of_host(U8StringView host, uint16_t port = TCPProtocolConfig::PORT_DEFAULT) {
        TCPServerSocketConfig cfg(detail::make_root_record(FIELDS));
        cfg.set_host(host);
        cfg.set_port(port);
        return cfg;
    }
};

}
